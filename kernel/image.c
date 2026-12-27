// Image — the qid-keyed shared-text cache (REVENANT R-3; the Plan 9 Image).
//
// docs/REVENANT.md §4.4 + ARCH §28 I-36. See <thylacine/image.h> for the design;
// this file is the implementation. The cache is a fixed table of entries, each
// holding ONE handle_count ref on a BURROW_TYPE_FILE Burrow; a lookup of a
// matching file identity returns the existing Burrow (cross-Proc text share),
// else creates + registers a fresh one.
//
// REFCOUNT MODEL (the load-bearing invariant). A cached FILE Burrow is the SOLE
// clunk-er of its backing Spoor (R-1 adopt-and-clunk), so exactly one path ever
// closes a given Spoor:
//   - MISS: burrow_create_file ADOPTS the caller's spoor; the cache keeps the
//     construction handle ref (=1); a second burrow_ref gives the caller its
//     ref (handle_count=2). The Spoor is consumed by the Burrow's eventual free.
//   - HIT:  the cached Burrow already owns ITS spoor; the caller's spoor is
//     redundant -> spoor_clunk it (outside the lock; dev->close may sleep). The
//     cached Burrow is burrow_ref'd for the caller.
//   - LOST RACE (two Procs create the same image concurrently): the loser's
//     fresh Burrow is burrow_unref'd to {0,0} -> frees -> clunks ITS adopted
//     spoor. The winner is burrow_ref'd for the caller. One clunk per spoor.
// A registered Burrow holds its Spoor by a keep (spoor_keep), so the Dev learns
// when the cache is all that holds the file. A Burrow the cache did not register
// (private, a bypass, a lost race) holds a plain reference.
//
// EVICTION SAFETY (the SMP proof). Eviction picks only an IDLE victim
// (handle_count==1 [cache-only] && mapping_count==0 [unmapped]). Under
// g_image_lock such an entry gets no user: to map it a Proc must first
// image_lookup_or_create (which takes g_image_lock, burrow_ref ->
// handle_count>=2) THEN burrow_map — and it is locked out of g_image_lock while
// we evict. A fork's mapping and a fault's pin come only from a mapping that
// stands, so a handle_count==1 entry has NO in-flight mapper and mapping_count
// cannot rise.
//
// Two references are taken without g_image_lock. The last unmap of an image whose
// session nobody else holds turns its mapping into a handle, in one hold of
// v->lock, and drops that handle once it holds no lock
// (burrow_release_mapping_settled_deferred). And a fault pins the image over its
// read, while a sibling may unmap it. The counts are read here one after the other
// and without v->lock, so {2,0} can be read as {1,0}. The eviction is good all the
// same: the first maps nothing and reads no page, the second reads into a page of
// its own and finds no mapping to put it in; the slot is cleared under the lock, so
// no lookup finds the Burrow again; and which of the unrefs is the last is decided
// under v->lock. Only the number that image_cache_reclaim_dev returns can then be
// one too many.
//
// So the victim's burrow_unref OUTSIDE the lock frees at most once. Lock order:
// g_image_lock -> v->lock (burrow_ref/unref take v->lock); never the reverse (the
// FILE free arm never re-enters the cache — the entry is always detached BEFORE
// the ref that frees is dropped).

#include <thylacine/burrow.h>
#include <thylacine/dev.h>           // Dev.content_versioned
#include <thylacine/extinction.h>
#include <thylacine/image.h>
#include <thylacine/page.h>          // PAGE_SIZE
#include <thylacine/sched.h>         // sched_loop_offer
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>         // struct Spoor + spoor_clunk + SPOOR_MAGIC + qid
#include <thylacine/types.h>         // SIZE_MAX
#include "../mm/phys.h"               // capacity_set_reclaim (B-1a' audit F8)

// One cache slot. `burrow` holds the cache's single handle_count ref. The key
// is the Spoor's file identity at install, at the content version the caller
// passes (a mapping's probe, or the Spoor's qid.vers).
struct image_entry {
    bool           used;
    bool           exec;            // #45 audit F1: key discriminator (X-ness)
    int            dc;
    u64            devno;
    u64            qid_path;
    u32            qid_vers;
    u64            file_offset;
    size_t         size;            // page-rounded segment size (== Burrow->size)
    struct Burrow *burrow;          // cache's single handle ref
    u64            lru;             // last-use stamp (LRU victim selection)
    bool           unnamed;         // its file lost a name: leaves once nobody uses it
};

// BSS-zeroed: every slot starts used=false; the lock starts unlocked
// (SPIN_LOCK_INIT == {0}); the clock + counters start 0. So no allocation is
// needed at init (mirrors kernel/pci_handle.c's g_pci_claims). Plain spin_lock:
// process-context only (exec is process context), never from IRQ — so nesting
// the process-context v->lock under it is sound.
static struct image_entry g_image[IMAGE_CACHE_MAX];
static spin_lock_t        g_image_lock = SPIN_LOCK_INIT;
static u64                g_image_clock;      // monotonic LRU source (under lock)
static bool               g_image_inited;

// Diagnostics (under the lock; a future /ctl image-stats surface + the tests).
static u64 g_image_hits;          // returned an existing cached Burrow
static u64 g_image_creates;       // registered a fresh Burrow
static u64 g_image_evictions;     // dropped a victim to make room
static u64 g_image_bypass;        // created un-cached (table full of live images)
static u64 g_image_private;       // created un-cached (the file is not versioned content)
static u64 g_image_reclaims;      // B-1a' audit F8: reclaim calls that freed a page
static u64 g_image_reclaimed_pages;
static u32 g_image_unnamed;       // entries marked `unnamed`, so a pass with none looks at nothing

static u32 image_cache_reclaim(u32 want);

void image_cache_init(void) {
    if (g_image_inited)
        extinction("image_cache_init called twice");
    g_image_inited = true;
    capacity_set_reclaim(image_cache_reclaim);
}

// Page-round a length the same way burrow_create_file does, so the cache key's
// `size` matches the Burrow's `size` exactly.
static size_t page_round(size_t length) {
    return ((length + PAGE_SIZE - 1) / PAGE_SIZE) * PAGE_SIZE;
}

// Key match against an input (spoor, file_offset, page-rounded size, exec). Read
// under g_image_lock. `exec` (#45 audit F1) splits an R+X segment from an R-only
// segment sharing a file window, and is each Burrow's exec class (file_exec):
// the fault arm syncs every fill of an exec-class Burrow, and vma_args_ok
// refuses an executable mapping of any other.
_Static_assert(sizeof(((struct image_entry *)0)->devno) == sizeof(((struct Spoor *)0)->devno),
               "the Image cache key carries the whole devno");
static bool key_match(const struct image_entry *e, const struct Spoor *s, u32 vers,
                      u64 file_offset, size_t size, bool exec) {
    return e->used &&
           e->exec        == exec &&
           e->dc          == s->dc &&
           e->devno       == s->devno &&
           e->qid_path    == s->qid.path &&
           e->qid_vers    == vers &&
           e->file_offset == file_offset &&
           e->size        == size;
}

// Pick a slot to install a new entry: a free slot if any, else the LRU IDLE
// victim (handle_count==1 && mapping_count==0 — see the eviction-safety proof in
// the file header), else -1 (every entry is in active use -> caller bypasses the
// cache). Called under g_image_lock.
static int find_install_slot(void) {
    for (int i = 0; i < IMAGE_CACHE_MAX; i++)
        if (!g_image[i].used)
            return i;

    int victim = -1;
    u64 best = (u64)-1;
    for (int i = 0; i < IMAGE_CACHE_MAX; i++) {
        struct Burrow *b = g_image[i].burrow;
        // Stable under the lock for a handle_count==1 entry (no in-flight mapper
        // can exist — it would hold handle_count>=2): a true idle image.
        if (burrow_handle_count(b) == 1 && burrow_mapping_count(b) == 0) {
            if (g_image[i].lru < best) {
                best = g_image[i].lru;
                victim = i;
            }
        }
    }
    return victim;
}

// The entry goes, under g_image_lock. Its reference is the caller's to drop, past the lock.
static struct Burrow *entry_leave(struct image_entry *e) {
    struct Burrow *b = e->burrow;
    b->cached = false;
    e->used   = false;
    e->burrow = NULL;
    if (e->unnamed) { e->unnamed = false; g_image_unnamed--; }
    return b;
}

// The idle images whose file lost a name leave. One at a time: each free is past the lock and may sleep.
static void unnamed_leave(void) {
    for (u32 gone = 0;; gone++) {
        struct Burrow *victim = NULL;
        spin_lock(&g_image_lock);
        for (int i = 0; g_image_unnamed && !victim && i < IMAGE_CACHE_MAX; i++) {
            const struct image_entry *e = &g_image[i];
            if (!e->used || !e->unnamed || burrow_handle_count(e->burrow) != 1 ||
                burrow_mapping_count(e->burrow) != 0)
                continue;
            victim = entry_leave(&g_image[i]);
            g_image_evictions++;
        }
        spin_unlock(&g_image_lock);
        if (!victim) return;
        if (gone > 0) sched_loop_offer(SCHED_LOOP_STRIDE - 1u);
        burrow_unref(victim);
    }
}

// An image in use stays an entry until it is idle: out of the table its pages would be
// nobody's, and the table's size would bound no longer how many such images there are.
// Another name of the file, if it has one, costs a mapper no more than a new image.
void image_cache_name_gone(int dc, u64 devno, u64 qid_path) {
    spin_lock(&g_image_lock);
    for (int i = 0; i < IMAGE_CACHE_MAX; i++) {
        struct image_entry *e = &g_image[i];
        if (e->used && !e->unnamed && e->dc == dc && e->devno == devno && e->qid_path == qid_path) {
            e->unnamed = true;
            g_image_unnamed++;
        }
    }
    spin_unlock(&g_image_lock);
    unnamed_leave();
}

struct Burrow *image_lookup_or_create(struct Spoor *spoor, u64 file_offset,
                                      size_t length, bool exec, u64 file_limit,
                                      struct AddrSpace *payer, bool payer_exempt) {
    if (!spoor)
        return NULL;
    return image_lookup_or_create_at(spoor, file_offset, length, exec, file_limit,
                                     payer, payer_exempt, spoor->qid.vers);
}

struct Burrow *image_lookup_or_create_at(struct Spoor *spoor, u64 file_offset,
                                         size_t length, bool exec, u64 file_limit,
                                         struct AddrSpace *payer, bool payer_exempt,
                                         u32 key_vers) {
    if (!spoor)
        return NULL;
    if (spoor->magic != SPOOR_MAGIC)
        extinction("image_lookup_or_create: spoor has bad magic (UAF?)");
    // length==0 / overflow are caller bugs -> NULL WITHOUT consuming the spoor
    // (the caller still owns it), mirroring burrow_create_file's NULL-on-bad-arg.
    if (length == 0)
        return NULL;
    if (length > SIZE_MAX - (PAGE_SIZE - 1))
        return NULL;
    // Every file Burrow is made below, so no page-in ever reads a conversation. The
    // callers say why; tools/check-kernel-stack.py counts on it.
    if (spoor->qid.type & QTPOLL)
        return NULL;

    size_t size = page_round(length);

    // Vote 114: only versioned content is shared and kept past its last unmap.
    // Any other file maps privately: its own Burrow, never registered, so its
    // Spoor -- and whatever state the server keeps for that open, a netd
    // connection slot -- lives exactly as long as a mapping of it, and no
    // later mapper is served this one's bytes. dev9p answers false too for an
    // open that can stage, whose read serves bytes the server may yet refuse
    // (vote M29). A private image is never registered, so it never answers a
    // hit; asking before the search also keeps an unversioned open from taking
    // a versioned entry's Burrow.
    if (!spoor->dev || !spoor->dev->content_versioned ||
        !spoor->dev->content_versioned(spoor)) {
        struct Burrow *own = burrow_create_file(spoor, file_offset, length, exec);
        if (!own)
            return NULL;                     // no ref taken; caller still owns spoor
        own->file_limit = file_limit;        // private here, as on the miss arm
        // Vote 118: its pages are the mapper's, so it is born with a payer.
        burrow_payer_set(own, payer, payer_exempt);
        spin_lock(&g_image_lock);
        g_image_private++;
        spin_unlock(&g_image_lock);
        return own;
    }

    // A program that ran when its file was removed has ended since, perhaps.
    unnamed_leave();

    // --- pass 1: search the cache ---
    spin_lock(&g_image_lock);
    for (int i = 0; i < IMAGE_CACHE_MAX; i++) {
        if (key_match(&g_image[i], spoor, key_vers, file_offset, size, exec)) {
            struct Burrow *cached = g_image[i].burrow;
            burrow_ref(cached);              // the caller's handle ref
            g_image[i].lru = ++g_image_clock;
            g_image_hits++;
            spin_unlock(&g_image_lock);
            // The caller's spoor is redundant (the cached Burrow owns its own).
            // Consume it OUTSIDE the lock — spoor_clunk -> dev->close may sleep.
            spoor_clunk(spoor);
            return cached;
        }
    }
    spin_unlock(&g_image_lock);

    // --- create OUTSIDE the lock (burrow_create_file may sleep; it ADOPTS spoor) ---
    struct Burrow *fresh = burrow_create_file(spoor, file_offset, length, exec);
    if (!fresh)
        return NULL;                         // no ref taken; caller still owns spoor
    // #194: stamp the caller-sampled backing size BEFORE publication (fresh is
    // private here -- no lock needed, no reader exists). The fault arm reads it
    // to refuse pages wholly past EOF. UNKNOWN keeps the pre-#194 unbounded
    // behavior -- admissible only because the sole size-less backing Dev is the
    // baked ramfs, which no guest can write (the header's failure-policy note).
    fresh->file_limit = file_limit;

    // --- pass 2: re-search (the create race) + install ---
    spin_lock(&g_image_lock);
    for (int i = 0; i < IMAGE_CACHE_MAX; i++) {
        if (key_match(&g_image[i], spoor, key_vers, file_offset, size, exec)) {
            // Lost the race: a concurrent exec registered the same image first.
            struct Burrow *winner = g_image[i].burrow;
            burrow_ref(winner);              // the caller's handle ref
            g_image[i].lru = ++g_image_clock;
            g_image_hits++;
            spin_unlock(&g_image_lock);
            // Discard our surplus Burrow: the last unref frees it + clunks the
            // spoor it adopted (so the spoor is consumed exactly once).
            burrow_unref(fresh);
            return winner;
        }
    }

    int slot = find_install_slot();
    if (slot < 0) {
        // Cache full of live images: BYPASS. Return `fresh` as-is — handle_count
        // is 1 (== the caller's ref; NO cache ref); it lives on its mapping and
        // frees at unmap. Fail-safe degrade, never an exec failure.
        g_image_bypass++;
        spin_unlock(&g_image_lock);
        // Vote 118 (round 34 F2): never registered, never served to another
        // mapper, never idle-reclaimable -- a private image in all but how it
        // got here, so its pages are its payer's like any private image's.
        burrow_payer_set(fresh, payer, payer_exempt);
        return fresh;
    }

    // Install. The cache KEEPS the construction ref (=1); bump for the caller (=2).
    struct Burrow *victim = NULL;
    if (g_image[slot].used) {
        victim = entry_leave(&g_image[slot]);
        g_image_evictions++;
    }
    burrow_ref(fresh);                        // the caller's handle ref (cache keeps the original)
    g_image[slot].used        = true;
    g_image[slot].exec        = exec;
    g_image[slot].dc          = spoor->dc;
    g_image[slot].devno       = spoor->devno;
    g_image[slot].qid_path    = spoor->qid.path;
    g_image[slot].qid_vers    = key_vers;
    g_image[slot].file_offset = file_offset;
    g_image[slot].size        = size;
    g_image[slot].burrow      = fresh;
    fresh->cached             = true;
    g_image[slot].lru         = ++g_image_clock;
    g_image_creates++;
    spin_unlock(&g_image_lock);
    // The entry's hold on the file is a keep (ARCH 21.12 part 7): the file stays
    // charged to whoever opened it until only entries hold it. Outside the lock,
    // because with no other holder it hands the file over here; the caller's
    // reference keeps `fresh` from being evicted meanwhile.
    burrow_keep_spoor(fresh);

    if (victim)
        burrow_unref(victim);                 // drop the cache's ref: {1,0} -> {0,0} -> free + clunk spoor
    return fresh;
}

// B-1a' audit F8: the pool's reclaim step (mm/phys.h capacity_set_reclaim;
// registered by image_cache_init). Strips IDLE images -- cached, mapped by no
// one, holding resident pages -- of their pages, least recently used first,
// until `want` pages are freed or no idle image holds a page -- each pick
// strips only what is still wanted (B-1a' audit F14), so a refused allocation
// costs the cache its own size and an image stripped in part yields the rest
// on the next pick. The entry stays cached, and empty once every page has
// gone; the next mapper pages it in again (the Plan 9 imagereclaim shape: the
// Image outlives its pages). Returns the pages freed. Runs in the
// allocating context under whatever that holds (as->lock for a
// fault); takes g_image_lock -> v->lock -> the buddy, never the cache's own
// allocation path, and allocates nothing.
static u32 image_cache_reclaim(u32 want) {
    u32 freed = 0;
    spin_lock(&g_image_lock);
    while (freed < want) {
        // The least recently used IDLE entry that still holds pages. An idle
        // entry ({1,0}) gets no user under g_image_lock -- the file header's
        // eviction proof: a mapper must pass through this lock first, and neither
        // reference taken without it puts a page of the image into a page table --
        // so the strip below, under the lock, takes pages that no PTE names (the
        // last mapping's teardown cleared them). A fault that still pins it, read
        // here as idle, finds no mapping when it looks again under as->lock.
        int victim = -1;
        u64 best = (u64)-1;
        for (int i = 0; i < IMAGE_CACHE_MAX; i++) {
            if (!g_image[i].used) continue;
            struct Burrow *b = g_image[i].burrow;
            if (burrow_handle_count(b) != 1 || burrow_mapping_count(b) != 0) continue;
            if (burrow_image_resident_count(b) == 0) continue;
            if (g_image[i].lru < best) { best = g_image[i].lru; victim = i; }
        }
        if (victim < 0) break;
        freed += burrow_image_strip(g_image[victim].burrow, want - freed);
    }
    if (freed) { g_image_reclaims++; g_image_reclaimed_pages += freed; }
    spin_unlock(&g_image_lock);
    return freed;
}

// A few at a time, so the stack holds no table-sized array: each batch's victims
// are detached under the lock and freed outside it, as in find_install_slot's
// eviction.
#define IMAGE_RECLAIM_BATCH 8
int image_cache_reclaim_dev(int dc, u64 devno) {
    int total = 0;
    u32 gone  = 0;
    for (;;) {
        struct Burrow *victims[IMAGE_RECLAIM_BATCH];
        int nv = 0;
        spin_lock(&g_image_lock);
        for (int i = 0; i < IMAGE_CACHE_MAX && nv < IMAGE_RECLAIM_BATCH; i++) {
            if (!g_image[i].used || g_image[i].dc != dc || g_image[i].devno != devno)
                continue;
            struct Burrow *b = g_image[i].burrow;
            if (burrow_handle_count(b) == 1 && burrow_mapping_count(b) == 0) {
                victims[nv++] = entry_leave(&g_image[i]);
                g_image_evictions++;
            }
        }
        spin_unlock(&g_image_lock);
        for (int i = 0; i < nv; i++) {
            // Between two images: one may be too short to offer the CPU itself.
            if (gone++ > 0) sched_loop_offer(SCHED_LOOP_STRIDE - 1u);
            // An open file, or another window of the same one, holds on to the
            // Spoor, and then this entry gives nothing back.
            if (spoor_keep_is_last(victims[i]->spoor)) total++;
            burrow_unref(victims[i]);
        }
        if (nv < IMAGE_RECLAIM_BATCH) return total;
    }
}

#ifdef KERNEL_TESTS
int image_cache_live_count_for_test(void) {
    spin_lock(&g_image_lock);
    int n = 0;
    for (int i = 0; i < IMAGE_CACHE_MAX; i++)
        if (g_image[i].used)
            n++;
    spin_unlock(&g_image_lock);
    return n;
}

int image_cache_evict_idle_for_test(void) {
    struct Burrow *victims[IMAGE_CACHE_MAX];
    int nv = 0;
    spin_lock(&g_image_lock);
    for (int i = 0; i < IMAGE_CACHE_MAX; i++) {
        if (!g_image[i].used)
            continue;
        struct Burrow *b = g_image[i].burrow;
        if (burrow_handle_count(b) == 1 && burrow_mapping_count(b) == 0) {
            victims[nv++] = entry_leave(&g_image[i]);
        }
    }
    spin_unlock(&g_image_lock);
    // Outside the lock: each victim was the cache's last ref ({1,0}) on an entry
    // reachable by no other path (just detached) -> unref frees + clunks spoor.
    for (int i = 0; i < nv; i++)
        burrow_unref(victims[i]);
    return nv;
}

u32 image_cache_test_release(void) {
    struct Burrow *held[IMAGE_CACHE_MAX];
    u32 n = 0;
    spin_lock(&g_image_lock);
    for (int i = 0; i < IMAGE_CACHE_MAX; i++) {
        if (!g_image[i].used)
            continue;
        const struct Burrow *b = g_image[i].burrow;
        if (burrow_handle_count(b) == 1 && burrow_mapping_count(b) == 0)
            continue;
        held[n++] = entry_leave(&g_image[i]);
    }
    spin_unlock(&g_image_lock);
    for (u32 i = 0; i < n; i++)
        burrow_unref(held[i]);      // the cache's own; the leaked one keeps the image
    return n;
}

u64 image_cache_hits_for_test(void)      { return g_image_hits; }
u64 image_cache_creates_for_test(void)   { return g_image_creates; }
u64 image_cache_evictions_for_test(void) { return g_image_evictions; }
u64 image_cache_private_for_test(void)   { return g_image_private; }
u64 image_cache_reclaims_for_test(void)        { return g_image_reclaims; }
u64 image_cache_reclaimed_pages_for_test(void) { return g_image_reclaimed_pages; }
#endif
