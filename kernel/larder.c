// The Larder -- the guest-side 9P FS cache. L1c: the substrate + the attr
// sub-cache. See <thylacine/larder.h> for the design + the fs_cache.tla mapping;
// docs/LARDER-DESIGN.md for the full scripture; ARCH section 28 I-38.

#include <thylacine/larder.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>     // KP_ZERO for the lazy page-entry array
#include <thylacine/sched.h>
#include "../mm/phys.h"   // the user page pool, for a user's session
#include "../mm/slub.h"   // kmalloc / kfree for the L1e page-buffer pool

// A session with the system at both ends caches in the reserve, which was sized for it. Any
// other can have a server that says what its owner likes, a user's or a foreign machine's, so
// its tables and pages are user memory, and what the pool refuses is not cached. They are on
// the system cache account, as an image's pages are: whoever reads first would else pay for
// what all find there, and be refused memory of its own for it, past its own end too
// (SHARED-MEMORY-ACCOUNTING 3). Both leave l->lock a near-leaf. A table's zeroed array is
// asked for last: a pool with little left refuses a session on every fill, and should not
// have the array zeroed for each.
static void *mem_alloc(const struct larder *l, size_t bytes, unsigned flags) {
    return l->pooled ? alloc_user_bytes(account_system_cache(), bytes, flags, /*at_hand=*/true, /*exempt=*/false)
                     : kmalloc(bytes, flags | KP_NOWAIT);
}
static void mem_free(const struct larder *l, void *at, size_t bytes) {
    if (l->pooled) free_user_bytes(at, bytes);
    else if (at)   kfree(at);
}
// Whether a session can have a table's array and its one or two hashes, before it takes the first. A fill
// asks, and a write once for each page, for as long as the session has none.
static bool table_fits(const struct larder *l, size_t entries, size_t hash, unsigned hashes) {
    const size_t all[] = { entries, hash, hash };
    return !l->pooled || capacity_cache_fits(all, 1u + hashes);
}
// For what came from mem_alloc and was not written to. Large, and given back under l->lock.
static void mem_unused(const struct larder *l, void *at, size_t bytes) {
    if (l->pooled) free_user_bytes_unwritten(at, bytes);
    else if (at)   kfree(at);
}

// Page buffers on their way out. Each is wiped as it is freed, so they are taken off under
// l->lock and freed behind it, strung together through their own first bytes.
static void leaving_add(void **leaving, void *page) {
    *(void **)page = *leaving;
    *leaving       = page;
}
static void leaving_free(bool pooled, void *leaving) {
    while (leaving) {
        void *next = *(void **)leaving;
        if (pooled) free_user_bytes(leaving, LARDER_PAGE_SIZE);
        else        kfree(leaving);
        leaving = next;
    }
}

void larder_init(struct larder *l) {
    if (!l) return;
    // Self-sufficient zero (valid=false / gen=0 / heap ptrs NULL / diagnostics=0);
    // the kernel has no memset, so a byte loop, like dev9p's t_stat zero.
    for (size_t i = 0; i < sizeof(*l); i++) ((u8 *)l)[i] = 0;
    spin_lock_init(&l->lock);
}

// A cached page of the pool's is spare: larder_reclaim gives it back. The tables stay.
static void *page_alloc(const struct larder *l) {
    if (!l->pooled) return mem_alloc(l, LARDER_PAGE_SIZE, 0);
    struct page *p = alloc_user_cache_page(account_system_cache());
    return p ? pa_to_kva(page_to_pa(p)) : NULL;
}

// The sessions on the pool that cache pages, so that it can have them back. Taken before one
// l->lock. A session joins with its page table, so each on the list paid for one, and before its
// first page (page_slot_locked), so that no page counts as spare where the reclaim does not look.
static spin_lock_t    g_pooled_lock = SPIN_LOCK_INIT;
static struct larder *g_pooled;

void larder_use_pool(struct larder *l) { l->pooled = true; }

static bool page_ensure_array_locked(struct larder *l);
static bool pooled_found(const struct larder *l) { return !l->pooled || __atomic_load_n(&l->listed, __ATOMIC_ACQUIRE); }

// Before a fill, with no lock held.
static bool pooled_join(struct larder *l) {
    if (pooled_found(l)) return true;
    spin_lock(&l->lock);
    const bool paid = page_ensure_array_locked(l);
    spin_unlock(&l->lock);
    if (!paid) return false;
    spin_lock(&g_pooled_lock);
    if (!l->listed) {
        l->pooled_next = g_pooled;
        g_pooled       = l;
        __atomic_store_n(&l->listed, true, __ATOMIC_RELEASE);
    }
    spin_unlock(&g_pooled_lock);
    return true;
}

static void pooled_leave(struct larder *l) {
    if (!l->listed) return;
    spin_lock(&g_pooled_lock);
    for (struct larder **at = &g_pooled; *at; at = &(*at)->pooled_next) {
        if (*at == l) { *at = l->pooled_next; break; }
    }
    l->listed = false;
    spin_unlock(&g_pooled_lock);
}

// All three sub-caches share the O(1) index shape (the task-#25 page-cache
// pattern, generalized at the FID-LIFECYCLE re-size): a HEAP entry array
// (lazily allocated on the first install -- a non-cacheable client allocates
// none), a chained hash (pow2 buckets ~= 2*cap), a free-cursor for the fill
// phase, and CLOCK (second-chance) eviction once full. The coherence contract
// (gen guard / own-write invalidate / serve-copy-under-lock) is UNCHANGED --
// only the index + eviction mechanics differ from the L1c/L1d linear arrays.

// -- G4: the qid-scoped populate guard (larder.h "LARDER_INVAL_RING") ----------
//
// Every invalidation event bumps gen and logs the staled qid; an install skips
// iff ITS key was named in its (seq0, gen] window. Both run under l->lock.

static void inval_log_locked(struct larder *l, u64 qid_path, bool hard) {
    l->gen++;
    l->inval_qid[l->gen % LARDER_INVAL_RING]  = qid_path;
    l->inval_hard[l->gen % LARDER_INVAL_RING] = hard ? 1 : 0;
}

// Was `qid_path` staled by any event in (seq0, l->gen]? Fail-safe TRUE when the
// window exceeds the ring (evidence lost -> the pre-G4 global-skip behavior).
// Ring soundness: for n <= RING, slot s % RING (s in the window) was last
// written by seq s itself -- a later same-residue writer would exceed gen.
static bool inval_hits_locked(struct larder *l, u64 seq0, u64 qid_path) {
    u64 n = l->gen - seq0;
    if (n == 0) return false;
    if (n > LARDER_INVAL_RING) return true;
    for (u64 s = seq0 + 1; s <= l->gen; s++) {
        if (l->inval_qid[s % LARDER_INVAL_RING] == qid_path) return true;
    }
    l->inval_scope_passes++;   // the global gen would have skipped this fill
    return false;
}

bool larder_changed_since(struct larder *l, u64 seq0, u64 qid_path) {
    spin_lock(&l->lock);
    bool hit = inval_hits_locked(l, seq0, qid_path);
    spin_unlock(&l->lock);
    return hit;
}

// Fibonacci-hash mix of a two-part key into a pow2 bucket.
static inline u32 larder_bucket2(u32 nbuckets, u64 a, u64 b) {
    u64 h = (a + 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull;
    h ^= (b + 0x94D049BB133111EBull);
    h *= 0xBF58476D1CE4E5B9ull;
    return (u32)((h >> 33) & (u64)(nbuckets - 1u));
}

static inline u32 attr_bucket(u32 nbuckets, u64 qid) {
    return larder_bucket2(nbuckets, qid, 0);
}

static void attr_hash_link_locked(struct larder *l, s32 si) {
    struct larder_attr_ent *e = &l->attr[si];
    u32 b = attr_bucket(l->attr_nbuckets, e->qid_path);
    e->hnext = l->attr_hash[b];
    l->attr_hash[b] = si;
}

static void attr_hash_unlink_locked(struct larder *l, s32 si) {
    struct larder_attr_ent *e = &l->attr[si];
    u32 b = attr_bucket(l->attr_nbuckets, e->qid_path);
    s32 *pp = &l->attr_hash[b];
    while (*pp != -1) {
        if (*pp == si) { *pp = e->hnext; e->hnext = -1; return; }
        pp = &l->attr[*pp].hnext;
    }
    e->hnext = -1;
}

static bool attr_ensure_array_locked(struct larder *l) {
    if (l->attr) return true;
    u32 cap = LARDER_ATTR_ENTRIES;
    u32 nb = 1u; while (nb < cap * 2u) nb <<= 1;
    if (!table_fits(l, (size_t)cap * sizeof(struct larder_attr_ent), (size_t)nb * sizeof(s32), 1)) return false;
    s32 *hh = mem_alloc(l, (size_t)nb * sizeof(s32), 0);
    if (!hh) return false;
    struct larder_attr_ent *arr = mem_alloc(l, (size_t)cap * sizeof(*arr), KP_ZERO);
    if (!arr) { mem_unused(l, hh, (size_t)nb * sizeof(s32)); return false; }
    for (u32 i = 0; i < cap; i++) arr[i].hnext = -1;
    for (u32 i = 0; i < nb; i++)  hh[i] = -1;
    l->attr = arr; l->attr_cap = cap;
    l->attr_hash = hh; l->attr_nbuckets = nb;
    l->attr_used = 0; l->attr_hand = 0;
    return true;
}

// A forget moved the epoch: a slot stamped before it is as good as empty. It
// stays chained until a fill of its own key or CLOCK reuses it, and CLOCK's reuse
// unlinks it. Caller holds l->lock.
static inline bool attr_live(const struct larder *l,
                             const struct larder_attr_ent *e) {
    return e->valid && e->epoch == l->epoch;
}

static inline bool dentry_live(const struct larder *l,
                               const struct larder_dentry_ent *e) {
    return e->valid && e->epoch == l->epoch;
}

static inline bool page_live(const struct larder *l,
                             const struct larder_page_ent *e) {
    return e->valid && e->epoch == l->epoch;
}

// The one slot a key can hold, live or forgotten. A fill after a forget takes its
// key's old slot, so no number of forgets lengthens a chain. With none, *full (a fill asks)
// is the oldest slot of a chain that may take no more, else -1. Caller holds l->lock;
// the array exists.
static struct larder_attr_ent *attr_key_slot_locked(struct larder *l, u64 qid_path, s32 *full) {
    u32 b = attr_bucket(l->attr_nbuckets, qid_path), n = 0;
    s32 last = -1;
    for (s32 si = l->attr_hash[b]; si != -1; si = l->attr[si].hnext) {
        struct larder_attr_ent *e = &l->attr[si];
        if (e->valid && e->qid_path == qid_path)
            return e;
        last = si;
        n++;
    }
    if (full) *full = n < LARDER_CHAIN_MAX ? -1 : last;
    return NULL;
}

// Find the live slot holding `qid_path`, or NULL. Caller holds l->lock.
static struct larder_attr_ent *attr_find_locked(struct larder *l, u64 qid_path) {
    if (!l->attr) return NULL;
    struct larder_attr_ent *e = attr_key_slot_locked(l, qid_path, NULL);
    return e && attr_live(l, e) ? e : NULL;
}

// CLOCK over a full table: a slot used since the hand last came by gets a second chance. One
// hold of the lock gives at most LARDER_CHANCES of them, then takes the first it passed over,
// the oldest there. The hand goes on from where it stopped looking: left at the victim, it
// would take the ones it has just spared one by one, however often they are used.
static s32 attr_clock_evict_locked(struct larder *l) {
    u32 first = l->attr_hand, h = first;
    for (u32 looks = 0; looks < LARDER_CHANCES; looks++, h = (h + 1u) % l->attr_cap) {
        struct larder_attr_ent *e = &l->attr[h];
        if (!attr_live(l, e) || !e->ref) { first = h; h = (h + 1u) % l->attr_cap; break; }
        e->ref = false;
    }
    l->attr_hand = h;
    return (s32)first;
}

static const struct larder_who larder_by_number = { .kind = LARDER_WHO_NUMBER };

// An attribute is its file's: by number, or to the generation its reply carried
// (votes M34/M34a); a plain file's handle with no name asks the server.
static bool attr_serves(const struct larder_attr_ent *e, const struct larder_who *who) {
    if (who->kind == LARDER_WHO_NUMBER) return true;
    return who->kind == LARDER_WHO_GEN && e->gen_known && e->gen == who->gen;
}

// An own page is its writer's file's content: by number (a server without
// generations has no other name), or to the generation its writer registered.
static bool own_serves(const struct larder_page_ent *e, const struct larder_who *who) {
    if (who->kind == LARDER_WHO_NUMBER) return true;
    return who->kind == LARDER_WHO_GEN && e->own_has_gen && e->own_gen == who->gen;
}

bool larder_attr_serve(struct larder *l, u64 qid_path,
                       struct t_stat *out, u64 *seq0_out) {
    return larder_attr_serve_who(l, qid_path, &larder_by_number, out, seq0_out);
}

bool larder_attr_serve_who(struct larder *l, u64 qid_path, const struct larder_who *who,
                           struct t_stat *out, u64 *seq0_out) {
    if (!l || !out || !who) return false;
    spin_lock(&l->lock);
    struct larder_attr_ent *e = attr_find_locked(l, qid_path);
    // G3: a perm_only entry misses here -- the stat consumers read size/times,
    // exactly the fields the downgrade staled. The getattr this miss triggers
    // re-installs full (the upgrade).
    if (e && !e->perm_only && attr_serves(e, who)) {
        // Read: copy the whole entry out UNDER the lock (a concurrent invalidate
        // cannot tear it). CLOCK: touched.
        *out = e->attr;
        e->ref = true;
        l->attr_hits++;
        spin_unlock(&l->lock);
        return true;
    }
    // Miss: hand back the gen snapshot for the caller's install guard (captured
    // under the same lock as the failed lookup -- a single critical section).
    if (seq0_out) *seq0_out = l->gen;
    l->attr_misses++;
    spin_unlock(&l->lock);
    return false;
}

u64 larder_gen_snapshot(struct larder *l) {
    if (!l) return 0;
    spin_lock(&l->lock);
    u64 g = l->gen;
    spin_unlock(&l->lock);
    return g;
}

bool larder_attr_fresh_size(struct larder *l, u64 qid_path, u32 cvers,
                            u64 *size_out) {
    return larder_attr_fresh_size_who(l, qid_path, cvers, &larder_by_number, size_out);
}

bool larder_attr_fresh_size_who(struct larder *l, u64 qid_path, u32 cvers,
                                const struct larder_who *who, u64 *size_out) {
    if (!l || !size_out || !who) return false;
    spin_lock(&l->lock);
    struct larder_attr_ent *e = attr_find_locked(l, qid_path);
    // Freshness gate: cvers must match the reading fid's open-time qid.vers
    // (the page-serve rule -- larder.h). A stale/newer entry is a miss; a
    // perm_only entry too (its size is what the G3 downgrade staled).
    if (e && !e->perm_only && e->cvers == cvers && attr_serves(e, who)) {
        *size_out = e->attr.size;
        e->ref = true;              // CLOCK: touched
        spin_unlock(&l->lock);
        return true;
    }
    spin_unlock(&l->lock);
    return false;
}

// Choose the install slot for `qid_path`: an existing entry (overwrite), else the
// oldest of a full chain, else the free-cursor, else the CLOCK victim (a victim is
// unlinked from its old bucket, linked under the new key). Caller holds l->lock;
// the array exists. Never NULL.
static struct larder_attr_ent *attr_install_slot_locked(struct larder *l,
                                                        u64 qid_path) {
    s32 si;
    struct larder_attr_ent *e = attr_key_slot_locked(l, qid_path, &si);
    if (e) return e;                           // overwrite (revalidate-by-overwrite)
    if (si < 0 && l->attr_used < l->attr_cap) {
        si = (s32)l->attr_used++;              // fresh slot (KP_ZERO'd, hnext = -1)
    } else {
        if (si < 0) si = attr_clock_evict_locked(l);
        if (attr_live(l, &l->attr[si])) l->attr_evictions++;
        attr_hash_unlink_locked(l, si);
    }
    struct larder_attr_ent *ne = &l->attr[si];
    ne->valid = false;
    ne->qid_path = qid_path;
    attr_hash_link_locked(l, si);
    return ne;
}

void larder_attr_install(struct larder *l, u64 seq0, u64 qid_path,
                         u32 cvers, const struct t_stat *attr, const u64 *gen) {
    if (!l || !attr) return;
    spin_lock(&l->lock);
    // The gen guard, G4 qid-scoped: skip only if an invalidation event named
    // THIS qid since the seq0 snapshot -> the fetched value may be stale
    // relative to that event (the resurrection close, larder.h note (2)). An
    // unrelated qid's event no longer discards this fill.
    // The entry goes with the fill: it may be older than the open whose fetch
    // this was, and the serve trusts an entry without asking its version, so a
    // kept one would answer for the file as it was before that open.
    if (inval_hits_locked(l, seq0, qid_path)) {
        struct larder_attr_ent *old = attr_find_locked(l, qid_path);
        if (old) {
            attr_hash_unlink_locked(l, (s32)(old - l->attr));
            old->valid = false;
        }
        l->attr_install_skips++;
        spin_unlock(&l->lock);
        return;
    }
    // Lazy heap array (first install; OOM skips -- best-effort, I-38 never
    // depends on a fill; re-attempted next install, the task-#25 F1 posture).
    if (!attr_ensure_array_locked(l)) {
        spin_unlock(&l->lock);
        return;
    }
    struct larder_attr_ent *e = attr_install_slot_locked(l, qid_path);
    e->cvers     = cvers;
    e->valid     = true;
    e->epoch     = l->epoch;
    e->ref       = true;
    e->perm_only = false;      // a full fresh record upgrades a G3 downgrade
    e->gen_known = gen != NULL;
    e->gen       = gen ? *gen : 0;
    e->attr      = *attr;
    l->attr_installs++;
    spin_unlock(&l->lock);
}

bool larder_attr_gen(struct larder *l, u64 qid_path, u64 *gen_out) {
    if (!l || !gen_out) return false;
    spin_lock(&l->lock);
    struct larder_attr_ent *e = attr_find_locked(l, qid_path);
    bool known = e && e->gen_known;
    if (known) *gen_out = e->gen;
    spin_unlock(&l->lock);
    return known;
}

static void attr_invalidate_locked(struct larder *l, u64 qid_path) {
    // Log the event ALWAYS (the file was mutated even if it was not cached -- a
    // concurrent populate of THIS qid that fetched the pre-mutation value must
    // be skipped).
    inval_log_locked(l, qid_path, /*hard=*/true);
    struct larder_attr_ent *e = attr_find_locked(l, qid_path);
    if (e) {
        attr_hash_unlink_locked(l, (s32)(e - l->attr));   // drop from its bucket
        e->valid = false;
        l->attr_invalidations++;
    }
}

void larder_attr_invalidate(struct larder *l, u64 qid_path) {
    if (!l) return;
    spin_lock(&l->lock);
    attr_invalidate_locked(l, qid_path);
    spin_unlock(&l->lock);
}

void larder_attr_downgrade(struct larder *l, u64 qid_path) {
    if (!l) return;
    spin_lock(&l->lock);
    // An invalidation to the gen guard (a concurrent FULL populate of this dir
    // that observed pre-mutation times must be skipped) -- only the entry's
    // perm-servable core (mode/uid/gid + the immutable qid identity) survives,
    // and only the resolver's intermediate-hop X-check may read it (larder.h).
    inval_log_locked(l, qid_path, /*hard=*/false);
    struct larder_attr_ent *e = attr_find_locked(l, qid_path);
    if (e && !e->perm_only) {
        e->perm_only = true;
        l->attr_downgrades++;
    }
    spin_unlock(&l->lock);
}

// -- L1d: the dentry sub-cache --------------------------------------------------

// Byte-exact component compare (the kernel has no memcmp; names are short + not
// NUL-terminated -- name_len defines the extent).
static bool larder_name_eq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i]) return false;
    return true;
}

// The dentry key is (parent_qid_path, name bytes): fold the name through FNV-1a
// and mix with the parent for the bucket; the chain walk full-compares.
static u64 dentry_name_hash(const char *name, size_t n) {
    u64 h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= (u8)name[i]; h *= 0x100000001b3ull; }
    return h;
}

static void dentry_hash_link_locked(struct larder *l, s32 si) {
    struct larder_dentry_ent *e = &l->dentry[si];
    u32 b = larder_bucket2(l->dentry_nbuckets, e->parent_qid_path,
                           dentry_name_hash(e->name, e->name_len));
    e->hnext = l->dentry_hash[b];
    l->dentry_hash[b] = si;
}

static void dentry_hash_unlink_locked(struct larder *l, s32 si) {
    struct larder_dentry_ent *e = &l->dentry[si];
    u32 b = larder_bucket2(l->dentry_nbuckets, e->parent_qid_path,
                           dentry_name_hash(e->name, e->name_len));
    s32 *pp = &l->dentry_hash[b];
    while (*pp != -1) {
        if (*pp == si) { *pp = e->hnext; e->hnext = -1; return; }
        pp = &l->dentry[*pp].hnext;
    }
    e->hnext = -1;
}

static bool dentry_ensure_array_locked(struct larder *l) {
    if (l->dentry) return true;
    u32 cap = LARDER_DENTRY_ENTRIES;
    u32 nb = 1u; while (nb < cap * 2u) nb <<= 1;
    if (!table_fits(l, (size_t)cap * sizeof(struct larder_dentry_ent), (size_t)nb * sizeof(s32), 1)) return false;
    s32 *hh = mem_alloc(l, (size_t)nb * sizeof(s32), 0);
    if (!hh) return false;
    struct larder_dentry_ent *arr = mem_alloc(l, (size_t)cap * sizeof(*arr), KP_ZERO);
    if (!arr) { mem_unused(l, hh, (size_t)nb * sizeof(s32)); return false; }
    for (u32 i = 0; i < cap; i++) arr[i].hnext = -1;
    for (u32 i = 0; i < nb; i++)  hh[i] = -1;
    l->dentry = arr; l->dentry_cap = cap;
    l->dentry_hash = hh; l->dentry_nbuckets = nb;
    l->dentry_used = 0; l->dentry_hand = 0;
    return true;
}

// Find the dentry (parent_qid_path, name[0..name_len)), or NULL. Caller holds
// l->lock. A too-long name is never cached, so it can never match.
// The one slot a key can hold, as attr_key_slot_locked.
static struct larder_dentry_ent *dentry_key_slot_locked(struct larder *l,
                                                        u64 parent_qid_path,
                                                        const char *name,
                                                        size_t name_len, s32 *full) {
    u32 b = larder_bucket2(l->dentry_nbuckets, parent_qid_path,
                           dentry_name_hash(name, name_len)), n = 0;
    s32 last = -1;
    for (s32 si = l->dentry_hash[b]; si != -1; si = l->dentry[si].hnext) {
        struct larder_dentry_ent *e = &l->dentry[si];
        if (e->valid && e->parent_qid_path == parent_qid_path &&
            e->name_len == (u32)name_len && larder_name_eq(e->name, name, name_len))
            return e;
        last = si;
        n++;
    }
    if (full) *full = n < LARDER_CHAIN_MAX ? -1 : last;
    return NULL;
}

static struct larder_dentry_ent *dentry_find_locked(struct larder *l,
                                                    u64 parent_qid_path,
                                                    const char *name,
                                                    size_t name_len) {
    if (name_len == 0 || name_len > LARDER_DENTRY_NAME_MAX) return NULL;
    if (!l->dentry) return NULL;
    struct larder_dentry_ent *e =
        dentry_key_slot_locked(l, parent_qid_path, name, name_len, NULL);
    return e && dentry_live(l, e) ? e : NULL;
}

static s32 dentry_clock_evict_locked(struct larder *l) {
    u32 first = l->dentry_hand, h = first;
    for (u32 looks = 0; looks < LARDER_CHANCES; looks++, h = (h + 1u) % l->dentry_cap) {
        struct larder_dentry_ent *e = &l->dentry[h];
        if (!dentry_live(l, e) || !e->ref) { first = h; h = (h + 1u) % l->dentry_cap; break; }
        e->ref = false;
    }
    l->dentry_hand = h;
    return (s32)first;
}

bool larder_walk_serve(struct larder *l, u64 base_qid_path,
                       const char *const *names, const size_t *name_lens,
                       int nname, struct t_stat *sts,
                       int *nresolved, bool *is_miss, bool *leaf_perm_only) {
    if (!l || !names || !name_lens || !sts || !nresolved || !is_miss) return false;
    if (nname <= 0) return false;
    if (leaf_perm_only) *leaf_perm_only = false;
    spin_lock(&l->lock);
    u64 cur = base_qid_path;
    for (int i = 0; i < nname; i++) {
        struct larder_dentry_ent *d = dentry_find_locked(l, cur, names[i], name_lens[i]);
        if (!d) {
            // No cached name-binding for this hop -> the RPC must resolve it.
            l->dentry_misses++;
            spin_unlock(&l->lock);
            return false;
        }
        if (d->negative) {
            // Cached miss: the walk fails at component i (name[i] absent in cur).
            // Components [0..i) already filled sts; the caller returns a partial
            // walk. The resolver re-applies the parent X-check on the served
            // prefix, so the negative serve preserves the fail-ordering.
            d->ref = true;
            l->dentry_neg_hits++;
            *nresolved = i;
            *is_miss   = true;
            spin_unlock(&l->lock);
            return true;
        }
        // Positive: the walk reply's per-component attr comes from the attr
        // sub-cache (a miss there bails to the RPC, so a served qid always has a
        // coherent attr). Copy it out UNDER the lock -- no torn serve.
        // G3: a perm_only attr serves an INTERMEDIATE hop -- the resolver reads
        // only mode/uid/gid (the X-check) + the immutable qid fields there --
        // but NOT the final hop of the run: the LEAF record feeds STALK_STAT's
        // returned stat, the carried-attrs chain, and the cached-open
        // size/cvers gates, all of which read the fields the downgrade staled.
        // G2: with a non-NULL leaf_perm_only out, a perm_only LEAF serves and
        // is REPORTED instead of bailed -- only the bind-form dir-fid consume
        // (which reads mode/uid/gid + qid, all fresh) may accept; every other
        // caller treats the flag as a miss.
        struct larder_attr_ent *a = attr_find_locked(l, d->child_qid_path);
        if (!a || (a->perm_only && i == nname - 1 && !leaf_perm_only)) {
            l->dentry_misses++;
            spin_unlock(&l->lock);
            return false;
        }
        if (a->perm_only && i == nname - 1)
            *leaf_perm_only = true;
        sts[i] = a->attr;
        a->ref = true;
        d->ref = true;
        l->dentry_hits++;
        cur = d->child_qid_path;
    }
    // Full positive run.
    *nresolved = nname;
    *is_miss   = false;
    spin_unlock(&l->lock);
    return true;
}

bool larder_dentry_lookup(struct larder *l, u64 parent_qid_path,
                          const char *name, size_t name_len, u64 *child_out) {
    if (!l || !name || !child_out) return false;
    spin_lock(&l->lock);
    struct larder_dentry_ent *d =
        dentry_find_locked(l, parent_qid_path, name, name_len);
    if (!d || d->negative) {
        spin_unlock(&l->lock);
        return false;
    }
    *child_out = d->child_qid_path;
    spin_unlock(&l->lock);
    return true;
}

// HARD-event-only form of inval_hits_locked (the donate gate; see larder.h).
static bool inval_hard_hits_locked(struct larder *l, u64 seq0, u64 qid_path) {
    u64 n = l->gen - seq0;
    if (n == 0) return false;
    if (n > LARDER_INVAL_RING) return true;
    for (u64 s = seq0 + 1; s <= l->gen; s++) {
        u64 slot = s % LARDER_INVAL_RING;
        if (l->inval_hard[slot] && l->inval_qid[slot] == qid_path) return true;
    }
    return false;
}

bool larder_qid_staled_since(struct larder *l, u64 seq0, u64 qid_path) {
    if (!l) return true;   // no larder -> no evidence -> fail-safe stale
    spin_lock(&l->lock);
    bool staled = inval_hard_hits_locked(l, seq0, qid_path);
    spin_unlock(&l->lock);
    return staled;
}

// Choose the install slot for (parent_qid_path, name): an existing entry
// (overwrite), else the free-cursor, else the CLOCK victim (unlinked from its
// old bucket; the caller sets the key fields BEFORE we re-link). Caller holds
// l->lock; the array exists. Never returns NULL.
static struct larder_dentry_ent *dentry_install_slot_locked(struct larder *l,
                                                            u64 parent_qid_path,
                                                            const char *name,
                                                            size_t name_len) {
    s32 si;
    struct larder_dentry_ent *e =
        dentry_key_slot_locked(l, parent_qid_path, name, name_len, &si);
    if (e) return e;                           // overwrite (same key/bucket kept)
    if (si < 0 && l->dentry_used < l->dentry_cap) {
        si = (s32)l->dentry_used++;            // fresh slot (KP_ZERO'd, hnext = -1)
    } else {
        if (si < 0) si = dentry_clock_evict_locked(l);
        if (dentry_live(l, &l->dentry[si])) l->dentry_evictions++;
        dentry_hash_unlink_locked(l, si);      // drop the OLD (parent,name) key
    }
    struct larder_dentry_ent *ne = &l->dentry[si];
    ne->valid = false;
    ne->parent_qid_path = parent_qid_path;
    ne->name_len = (u32)name_len;
    for (size_t i = 0; i < name_len; i++) ne->name[i] = name[i];
    dentry_hash_link_locked(l, si);            // link under the NEW key
    return ne;
}

void larder_dentry_install(struct larder *l, u64 seq0, u64 parent_qid_path,
                           const char *name, size_t name_len,
                           u64 child_qid_path, bool negative) {
    if (!l || !name) return;
    if (name_len == 0 || name_len > LARDER_DENTRY_NAME_MAX) return;  // not cacheable
    spin_lock(&l->lock);
    // The gen guard (same as the attr install), G4-scoped to the PARENT qid:
    // every event that stales a (parent, name) binding -- a create/rename/
    // unlink's dentry invalidate, and the parent-attr invalidate/downgrade the
    // same mutation issues -- logs the parent, so a raced install of this
    // parent's chain skips while an unrelated file's event no longer does.
    if (inval_hits_locked(l, seq0, parent_qid_path)) {
        l->dentry_install_skips++;
        spin_unlock(&l->lock);
        return;
    }
    // Lazy heap array (first install; OOM skips -- best-effort).
    if (!dentry_ensure_array_locked(l)) {
        spin_unlock(&l->lock);
        return;
    }
    struct larder_dentry_ent *e =
        dentry_install_slot_locked(l, parent_qid_path, name, name_len);
    // Key fields (parent/name) were set by the slot chooser before linking.
    e->child_qid_path  = negative ? 0 : child_qid_path;
    e->valid           = true;
    e->epoch           = l->epoch;
    e->negative        = negative;
    e->ref             = true;
    l->dentry_installs++;
    spin_unlock(&l->lock);
}

void larder_dentry_invalidate_name(struct larder *l, u64 parent_qid_path,
                                   const char *name, size_t name_len) {
    if (!l) return;
    spin_lock(&l->lock);
    // Log the event ALWAYS, keyed by the PARENT (a concurrent walk populate of
    // this parent's chain that snapshotted gen before this mutation must be
    // skipped by the install guard -- even when the mutated name was not
    // itself cached; the same resurrection-close as the attr path).
    inval_log_locked(l, parent_qid_path, /*hard=*/false);
    // A single-name dir mutation (create/rename/unlink of exactly `name`) stales
    // ONLY the (parent, name) binding: the negative dentry a create fills, the
    // positive one an unlink empties, or a rename endpoint. Siblings under the
    // same parent are untouched -- creating "foo" does not change whether "bar"
    // exists (dentries are per-(parent,name) existence, populated from walks, not
    // dir listings), so a whole-parent drop was an over-broad superset that
    // forced every sibling to re-walk (the cold-band wga thrash this closes).
    // Name-specific matches fs_cache.tla's per-token OwnWrite(f), and it is O(1)
    // via the same (parent,name) hash the serve uses -- retiring the whole-parent
    // O(dentry_cap) scan and its task-#30 secondary-index seam in one move.
    if (l->dentry && name && name_len && name_len <= LARDER_DENTRY_NAME_MAX) {
        struct larder_dentry_ent *e =
            dentry_find_locked(l, parent_qid_path, name, name_len);
        if (e) {
            dentry_hash_unlink_locked(l, (s32)(e - l->dentry));
            e->valid = false;
            l->dentry_invalidations++;
        }
    }
    spin_unlock(&l->lock);
}

// -- L1e: the page sub-cache ----------------------------------------------------

// Copy `n` bytes (no freestanding memcpy -- the loom_bufcopy precedent, widened to
// 8-byte words for the up-to-4 KiB page copy). Word-copy only when both ends are
// 8-aligned (the page-aligned read fast path -- Go's .a reads); byte-copy otherwise
// (unaligned: UBSan-clean, correctness over speed). Both ends are kernel memory.
static void larder_pagecopy(u8 *dst, const u8 *src, u32 n) {
    if ((((u64)dst | (u64)src) & 7u) == 0) {
        u32 i = 0;
        for (; i + 8 <= n; i += 8) *(u64 *)(dst + i) = *(const u64 *)(src + i);
        for (; i < n; i++) dst[i] = src[i];
    } else {
        for (u32 i = 0; i < n; i++) dst[i] = src[i];
    }
}

// The L1e page cache is O(1)-per-op at scale (task #25): a chained hash keyed
// (qid_path, page_index) gives O(1) find; a free-cursor fills fresh slots O(1);
// a CLOCK (second-chance) hand evicts in a bounded step once full. Only dropping
// a whole file costs more the more of it is cached. All state is
// under l->lock. The coherence contract (gen-guard / cvers / own-write invalidate /
// serve-copy-under-lock) is UNCHANGED from the O(N) L1e -- only the index changes.

static inline u32 page_bucket(u32 nbuckets, u64 qid, u64 idx) {
    // Fibonacci-hash mix of the 128-bit key into a pow2 bucket. nbuckets is pow2.
    u64 h = (qid + 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull;
    h ^= (idx + 0x94D049BB133111EBull);
    h *= 0xBF58476D1CE4E5B9ull;
    return (u32)((h >> 33) & (u64)(nbuckets - 1u));
}

// Link slot `si` into its (already-set) key's bucket. Caller holds l->lock.
// The SECONDARY index (F3): buckets keyed by qid_path ALONE, so every page of one file
// shares a single qbucket -> larder_page_invalidate walks O(pages-of-file), not O(cap).
static inline u32 page_qbucket(u32 nbuckets, u64 qid_path) {
    return larder_bucket2(nbuckets, qid_path, 0);
}

// A slot is in both indexes or in neither, and `valid` says which. The chains go both ways: a
// file's pages are one chain, and the page that leaves is the oldest, the deepest in it.
static void page_link_locked(struct larder *l, s32 si, u64 qid_path, u64 page_index) {
    struct larder_page_ent *e = &l->page[si];
    e->qid_path   = qid_path;
    e->page_index = page_index;
    s32 *h = &l->page_hash[page_bucket(l->page_nbuckets, qid_path, page_index)];
    s32 *q = &l->page_qhash[page_qbucket(l->page_qnbuckets, qid_path)];
    e->hprev = -1;
    e->hnext = *h;
    if (*h != -1) l->page[*h].hprev = si;
    *h = si;
    e->qprev = -1;
    e->qnext = *q;
    if (*q != -1) l->page[*q].qprev = si;
    *q = si;
    e->valid = true;
}

static void page_unlink_locked(struct larder *l, s32 si) {
    struct larder_page_ent *e = &l->page[si];
    if (!e->valid) return;
    if (e->hprev != -1) l->page[e->hprev].hnext = e->hnext;
    else l->page_hash[page_bucket(l->page_nbuckets, e->qid_path, e->page_index)] = e->hnext;
    if (e->hnext != -1) l->page[e->hnext].hprev = e->hprev;
    if (e->qprev != -1) l->page[e->qprev].qnext = e->qnext;
    else l->page_qhash[page_qbucket(l->page_qnbuckets, e->qid_path)] = e->qnext;
    if (e->qnext != -1) l->page[e->qnext].qprev = e->qprev;
    e->valid = false;
}

// A slot's buffer is one page, kept as its number so that the entry is 64 bytes.
_Static_assert(LARDER_PAGE_SIZE == PAGE_SIZE && LARDER_PAGE_SIZE <= 0xffffu, "a buffer is one page");
static u8 *page_bytes(const struct larder_page_ent *e) {
    return pa_to_kva((paddr_t)(e->pfn1 - 1u) << PAGE_SHIFT);
}

// Lazily allocate the page-entry array + hash on the first install (a cacheable
// client only) -- page[] is heap so a non-cacheable client (netd) carries neither.
// Returns true if ready, false on OOM (the caller skips the install -- best-effort;
// I-38 never depends on a fill).
static bool page_ensure_array_locked(struct larder *l) {
    if (l->page) return true;
    u32 cap = LARDER_PAGE_ENTRIES;
    u32 nb = 1u; while (nb < cap * 2u) nb <<= 1;    // pow2 >= 2*cap (~50% load)
    if (!table_fits(l, (size_t)cap * sizeof(struct larder_page_ent), (size_t)nb * sizeof(s32), 2)) return false;
    s32 *hh = mem_alloc(l, (size_t)nb * sizeof(s32), 0);
    s32 *qh = mem_alloc(l, (size_t)nb * sizeof(s32), 0);   // the F3 qid_path-only index
    struct larder_page_ent *arr = hh && qh
        ? mem_alloc(l, (size_t)cap * sizeof(*arr), KP_ZERO) : NULL;
    if (!arr) {
        mem_unused(l, qh, (size_t)nb * sizeof(s32));
        mem_unused(l, hh, (size_t)nb * sizeof(s32));
        return false;
    }
    for (u32 i = 0; i < nb; i++) { hh[i] = -1; qh[i] = -1; }   // empty buckets
    l->page = arr; l->page_cap = cap;
    l->page_hash = hh; l->page_nbuckets = nb;
    l->page_qhash = qh; l->page_qnbuckets = nb;
    l->page_used = 0; l->page_free = -1; l->page_hand = -1;
    return true;
}

// The one slot a key can hold, as attr_key_slot_locked. A slot found here held
// content, so it has its buffer.
static struct larder_page_ent *page_key_slot_locked(struct larder *l, u64 qid_path,
                                                    u64 page_index, s32 *full) {
    u32 b = page_bucket(l->page_nbuckets, qid_path, page_index), n = 0;
    s32 last = -1;
    for (s32 si = l->page_hash[b]; si != -1; si = l->page[si].hnext) {
        struct larder_page_ent *e = &l->page[si];
        if (e->qid_path == qid_path && e->page_index == page_index)
            return e;
        last = si;
        n++;
    }
    if (full) *full = n < LARDER_CHAIN_MAX ? -1 : last;
    return NULL;
}

// O(1) chained find of the live slot for (qid_path, page_index), or NULL.
static struct larder_page_ent *page_find_locked(struct larder *l, u64 qid_path,
                                                u64 page_index) {
    if (!l->page) return NULL;
    struct larder_page_ent *e = page_key_slot_locked(l, qid_path, page_index, NULL);
    return e && page_live(l, e) ? e : NULL;
}

// CLOCK second-chance over the slots with a buffer, which in a full table are all of them:
// the first not read since the hand last came by, or empty, else as attr_clock_evict_locked.
// l->lock held, the ring not empty.
static s32 page_clock_evict_locked(struct larder *l) {
    s32 first = l->page[l->page_hand].bnext;
    for (u32 looks = 0; looks < LARDER_CHANCES; looks++) {
        s32 si = l->page_hand = l->page[l->page_hand].bnext;
        struct larder_page_ent *e = &l->page[si];
        if (!page_live(l, e) || !e->ref) { first = si; break; }
        e->ref = false;
    }
    return first;
}

// Written under l->lock; larder_reclaim compares the sessions' without it.
static void page_bufs_set(struct larder *l, u32 n) { __atomic_store_n(&l->page_bufs, n, __ATOMIC_RELAXED); }

// An empty slot with a buffer, for an install; -1 with none to be had. The key's chain is full:
// its oldest slot. Else a page more while there is a slot for it and memory, else the CLOCK's
// victim, whose buffer is there: a session the pool gives nothing more goes on with the pages
// it has. One that is not on the list gets none.
static s32 page_slot_locked(struct larder *l, s32 full) {
    bool room = full < 0 && pooled_found(l) && (l->page_free >= 0 || l->page_used < l->page_cap);
    void *at  = room ? page_alloc(l) : NULL;
    if (!at) {
        if (l->page_bufs == 0) return -1;
        s32 vi = full < 0 ? page_clock_evict_locked(l) : full;
        if (page_live(l, &l->page[vi])) l->page_evictions++;
        page_unlink_locked(l, vi);
        return vi;
    }
    s32 si = l->page_free;
    if (si >= 0) l->page_free = l->page[si].bnext;
    else         si = (s32)l->page_used++;
    struct larder_page_ent *e = &l->page[si];
    e->pfn1 = (u32)(kva_to_pa(at) >> PAGE_SHIFT) + 1u;
    // On the ring behind the hand, to be looked at last.
    if (l->page_hand < 0) {
        e->bnext = si;
    } else {
        e->bnext = l->page[l->page_hand].bnext;
        l->page[l->page_hand].bnext = si;
    }
    l->page_hand = si;
    page_bufs_set(l, l->page_bufs + 1u);
    return si;
}

// Up to `want` page buffers of one session taken off, as the CLOCK picks: what an empty slot
// kept, then what nobody has read since the hand last came by. Each step gives a page or
// spends a chance. The caller frees `leaving` once it holds no lock.
static u32 pages_give_back_locked(struct larder *l, u32 want, void **leaving) {
    u32 got = 0, chances = LARDER_CHANCES;
    if (l->pooled && l->page_bufs) capacity_spare_taken();
    while (got < want && l->page_bufs) {
        struct larder_page_ent *before = &l->page[l->page_hand];
        s32 si = before->bnext;
        struct larder_page_ent *e = &l->page[si];
        l->page_give_looks++;
        if (page_live(l, e)) {
            if (e->ref && chances) {
                chances--;
                e->ref       = false;
                l->page_hand = si;
                continue;
            }
            l->page_evictions++;
        }
        if (e == before) l->page_hand = -1;
        else             before->bnext = e->bnext;
        leaving_add(leaving, page_bytes(e));
        page_unlink_locked(l, si);
        e->pfn1      = 0;
        e->bnext     = l->page_free;
        l->page_free = si;
        page_bufs_set(l, l->page_bufs - 1u);
        got++;
    }
    return got;
}

static u32 larder_give_back(struct larder *l, u32 want, void **leaving) {
    spin_lock(&l->lock);
    u32 got = pages_give_back_locked(l, want, leaving);
    spin_unlock(&l->lock);
    return got;
}

// The pool's step before it refuses an allocation (capacity_set_reclaim): a cached page can
// be read again, and what is asked for cannot wait. The session that holds the most gives, so
// that nobody's hoard outlives another's few pages; if it had fewer than are wanted, so has each
// of the others, and they give as they come. Before the answer is that there is nothing, one that
// shows none is asked too: its lock is held from before the pool counts a page until page_bufs
// does, and behind it the session gets none until the caller has asked again. The caller asks again while it
// is short, so the locks are let go between. A fill never comes here (alloc_user_pages_at_hand), so no caller holds
// an l->lock.
static u32 larder_reclaim(u32 want) {
    struct larder *most = NULL;
    void *leaving = NULL;
    u32 bufs = 0, got = 0;
    if (want < LARDER_GIVE_MIN) want = LARDER_GIVE_MIN;
    if (want > LARDER_GIVE_MAX) want = LARDER_GIVE_MAX;
    spin_lock(&g_pooled_lock);
    for (struct larder *l = g_pooled; l; l = l->pooled_next) {
        u32 n = __atomic_load_n(&l->page_bufs, __ATOMIC_RELAXED);
        if (n > bufs) { bufs = n; most = l; }
    }
    if (most) got = larder_give_back(most, want, &leaving);
    for (struct larder *l = g_pooled; l && got < want; l = l->pooled_next)
        if (got == 0 || __atomic_load_n(&l->page_bufs, __ATOMIC_RELAXED)) got += larder_give_back(l, want - got, &leaving);
    spin_unlock(&g_pooled_lock);
    leaving_free(/*pooled=*/true, leaving);     // only such sessions are on the list
    return got;
}

void larder_reclaim_init(void) { capacity_set_reclaim(larder_reclaim); }

#ifdef KERNEL_TESTS
// Is the page cache whole? Every used slot is on the ring (with a buffer) or on the free list
// (with none), once; a valid one is in both chains of its key, whose links agree both ways and
// of which the first is no longer than it may be.
bool larder_pages_whole_for_test(struct larder *l) {
    spin_lock(&l->lock);
    u32 ring = 0, idle = 0, valid = 0, bad = 0;
    u32 chained[2] = { 0, 0 };
    if (l->page) {
        for (u32 i = 0; i < l->page_cap; i++) {
            const struct larder_page_ent *e = &l->page[i];
            valid += e->valid;
            bad   += (e->valid && !e->pfn1) || (i >= l->page_used && (e->pfn1 || e->valid));
        }
        s32 si = l->page_hand;
        while (l->page_hand >= 0 && ring <= l->page_cap) {
            bad += !l->page[si].pfn1;
            ring++;
            si = l->page[si].bnext;
            if (si == l->page_hand) break;
        }
        for (si = l->page_free; si != -1 && idle <= l->page_cap; si = l->page[si].bnext) {
            bad += l->page[si].pfn1 || l->page[si].valid;
            idle++;
        }
        for (u32 b = 0; b < l->page_nbuckets; b++) {
            s32 before = -1;
            u32 first = chained[0];
            for (si = l->page_hash[b]; si != -1 && chained[0] <= l->page_cap; si = l->page[si].hnext) {
                const struct larder_page_ent *e = &l->page[si];
                bad += !e->valid || e->hprev != before ||
                       page_bucket(l->page_nbuckets, e->qid_path, e->page_index) != b;
                before = si;
                chained[0]++;
            }
            bad += chained[0] - first > LARDER_CHAIN_MAX;
        }
        for (u32 b = 0; b < l->page_qnbuckets; b++) {
            s32 before = -1;
            for (si = l->page_qhash[b]; si != -1 && chained[1] <= l->page_cap; si = l->page[si].qnext) {
                const struct larder_page_ent *e = &l->page[si];
                bad += !e->valid || e->qprev != before || page_qbucket(l->page_qnbuckets, e->qid_path) != b;
                before = si;
                chained[1]++;
            }
        }
    }
    bool whole = bad == 0 && ring == l->page_bufs && ring + idle == l->page_used &&
                 chained[0] == valid && chained[1] == valid;
    spin_unlock(&l->lock);
    return whole;
}
#endif

u32 larder_page_serve(struct larder *l, u64 qid_path, u64 page_index,
                      u32 page_off, u32 want, u32 want_cvers,
                      u8 *out, u64 *seq0_out) {
    return larder_page_serve_who(l, qid_path, page_index, page_off, want, want_cvers,
                                 &larder_by_number, out, seq0_out);
}

u32 larder_page_serve_who(struct larder *l, u64 qid_path, u64 page_index,
                          u32 page_off, u32 want, u32 want_cvers,
                          const struct larder_who *who, u8 *out, u64 *seq0_out) {
    if (!l || !out || want == 0 || !who) return 0;
    spin_lock(&l->lock);
    struct larder_page_ent *e = page_find_locked(l, qid_path, page_index);
    // Serve only a fresh (cvers-matching), in-range slot. A cvers mismatch is a
    // cross-open external write (close-to-open); page_off >= valid_len is past the
    // page's known content (the caller's next read, at valid_len, refetches -- so
    // a partial page needs no EOF determination). Copy [0, chunk) out UNDER the
    // lock so a concurrent invalidate/evict cannot free `page` mid-copy.
    // An own page answers only its own file (votes M34/M34a) and never through
    // the version arm: its cvers field is 0, which a handle opened at version 0
    // would otherwise match.
    if (e && (e->own ? own_serves(e, who) : e->cvers == want_cvers) &&
        page_off < e->valid_len) {
        u32 avail = e->valid_len - page_off;
        u32 chunk = (want < avail) ? want : avail;
        larder_pagecopy(out, page_bytes(e) + page_off, chunk);
        e->ref = true;                 // CLOCK: touched -> second chance on evict
        l->page_hits++;
        spin_unlock(&l->lock);
        return chunk;
    }
    // Miss: hand back the gen snapshot for the caller's install guard (a stale slot
    // is left in place -- the subsequent install for the same key overwrites it).
    if (seq0_out) *seq0_out = l->gen;
    l->page_misses++;
    spin_unlock(&l->lock);
    return 0;
}

// The slot that (qid_path, page_index) is installed into, linked under that key and with a
// buffer; the caller fills it in the same hold of l->lock. NULL: none to be had.
static struct larder_page_ent *page_install_slot_locked(struct larder *l,
                                                        u64 qid_path,
                                                        u64 page_index) {
    s32 si;
    struct larder_page_ent *e = page_key_slot_locked(l, qid_path, page_index, &si);
    if (e) return e;                           // overwrite (revalidate; key/bucket kept)
    si = page_slot_locked(l, si);
    if (si < 0) return NULL;
    page_link_locked(l, si, qid_path, page_index);
    return &l->page[si];
}

void larder_page_install(struct larder *l, u64 seq0, u64 qid_path, u64 page_index,
                         u32 cvers, const u8 *data, u32 len) {
    if (!l || !data) return;
    if (len > LARDER_PAGE_SIZE) len = LARDER_PAGE_SIZE;
    if (!pooled_join(l)) return;
    spin_lock(&l->lock);
    // The gen guard (same as attr/dentry), G4-scoped to the file qid: every
    // event that stales this file's content (write-through/flush/OTRUNC page
    // invalidates + the attr invalidate the same mutation issues) logs this
    // qid; an unrelated file's event no longer discards the fill (the
    // measured 726-886 lost installs per S3 window under the global gen).
    if (inval_hits_locked(l, seq0, qid_path)) {
        l->page_install_skips++;
        spin_unlock(&l->lock);
        return;
    }
    // Lazily allocate the heap page-entry array (cacheable client, first install).
    // An OOM here skips the install -- best-effort, like the buffer alloc below.
    if (!page_ensure_array_locked(l)) {
        spin_unlock(&l->lock);
        return;
    }
    struct larder_page_ent *e = page_install_slot_locked(l, qid_path, page_index);
    // Neither kmalloc nor the pool, asked for what it has at hand, blocks (the allocator's own locks are
    // leaves below l->lock), so asking for the slot's buffer is safe under the spinlock.
    // With none the install is skipped (best-effort; the RPC already served the bytes --
    // I-38 never depends on a fill). Only a cacheable client reaches here, so netd
    // allocates no pages.
    if (!e) {
        spin_unlock(&l->lock);
        return;
    }
    larder_pagecopy(page_bytes(e), data, len);
    e->cvers      = cvers;
    e->valid_len  = (u16)len;
    e->epoch      = l->epoch;
    e->ref        = true;          // CLOCK: freshly installed -> a second chance
    e->own        = false;         // a read-populate observed SERVER content: the
                                   // own bypass upgrades to the normal cvers gate
    l->page_installs++;
    spin_unlock(&l->lock);
}

// Under l->lock, with page_off < LARDER_PAGE_SIZE and len <= the room after it.
static void page_install_own_locked(struct larder *l, u64 qid_path, u64 page_index,
                                    u32 page_off, const u8 *data, u32 len,
                                    const struct larder_who *writer) {
    bool has_gen = writer->kind == LARDER_WHO_GEN;
    u64  gen     = has_gen ? writer->gen : 0;
    if (!page_ensure_array_locked(l)) return;
    if (page_off != 0) {
        // Append-chain continuation ONLY: an existing OWN page ending exactly
        // at our start. A non-own boundary page is left as-is (it serves its
        // prefix; extending it would mix cvers-gated and own content). A gap
        // or overlap is skipped (appends are monotonic; anything else is a
        // shape this API refuses -- the wire serves those reads).
        struct larder_page_ent *e = page_find_locked(l, qid_path, page_index);
        if (e && e->own && e->valid_len == page_off &&
            e->own_has_gen == has_gen && e->own_gen == gen) {
            larder_pagecopy(page_bytes(e) + page_off, data, len);
            e->valid_len = (u16)(page_off + len);
            e->ref = true;
            l->page_own_installs++;
        }
        return;
    }
    struct larder_page_ent *e = page_install_slot_locked(l, qid_path, page_index);
    if (!e) return;
    larder_pagecopy(page_bytes(e), data, len);
    e->cvers     = 0;
    e->valid_len = (u16)len;
    e->epoch     = l->epoch;
    e->ref       = true;
    e->own       = true;
    e->own_has_gen = has_gen;
    e->own_gen     = gen;
    l->page_own_installs++;
}

void larder_page_install_own(struct larder *l, u64 qid_path, u64 page_index,
                             u32 page_off, const u8 *data, u32 len) {
    if (!l || !data || len == 0) return;
    if (page_off >= LARDER_PAGE_SIZE) return;
    if (len > LARDER_PAGE_SIZE - page_off) len = LARDER_PAGE_SIZE - page_off;
    if (!pooled_join(l)) return;
    spin_lock(&l->lock);
    page_install_own_locked(l, qid_path, page_index, page_off, data, len,
                            &larder_by_number);
    spin_unlock(&l->lock);
}

bool larder_page_install_own_run(struct larder *l, u64 seq0, u64 qid_path,
                                 u64 off, u32 total, const u8 *buf,
                                 const struct larder_who *writer) {
    if (!l || !buf || total == 0 || !writer) return false;
    (void)pooled_join(l);
    spin_lock(&l->lock);
    bool hit = inval_hits_locked(l, seq0, qid_path);
    attr_invalidate_locked(l, qid_path);
    u64 seq1 = l->gen;               // this drop is the window's floor
    spin_unlock(&l->lock);
    u64 ps  = LARDER_PAGE_SIZE;
    u64 end = off + (u64)total;
    for (u64 idx = off / ps; !hit && idx <= (end - 1u) / ps; idx++) {
        u64 s = idx * ps;
        if (s < off) s = off;
        u64 e2 = (idx + 1u) * ps;
        if (e2 > end) e2 = end;
        spin_lock(&l->lock);
        hit = inval_hits_locked(l, seq1, qid_path);
        if (!hit)
            page_install_own_locked(l, qid_path, idx, (u32)(s - idx * ps),
                                    buf + (s - off), (u32)(e2 - s), writer);
        spin_unlock(&l->lock);
    }
    if (!hit) return true;
    spin_lock(&l->lock);
    l->page_own_skips++;
    spin_unlock(&l->lock);
    larder_page_invalidate(l, qid_path);
    return false;
}

static void page_drop_locked(struct larder *l, struct larder_page_ent *e) {
    if (page_live(l, e)) l->page_invalidations++;
    page_unlink_locked(l, (s32)(e - l->page));
}

void larder_page_invalidate(struct larder *l, u64 qid_path) {
    if (!l) return;
    spin_lock(&l->lock);
    // Log the event ALWAYS (a concurrent populate of THIS file that read the
    // pre-write content must be skipped -- the same guard as the attr/dentry
    // paths), even if no page array is allocated yet (a non-cacheable /
    // never-installed client).
    inval_log_locked(l, qid_path, /*hard=*/false);
    if (l->page) {
        // Walk ONLY this file's qbucket (every page of qid_path chains here), taking
        // each of its pages out of BOTH indexes -- O(pages-of-file + qbucket
        // collisions), never O(page_cap). The slot keeps its buffer for reuse. A
        // collision from another file (qid_path mismatch) stays.
        s32 next;
        for (s32 si = l->page_qhash[page_qbucket(l->page_qnbuckets, qid_path)]; si != -1; si = next) {
            struct larder_page_ent *e = &l->page[si];
            next = e->qnext;
            if (e->qid_path == qid_path) page_drop_locked(l, e);
        }
    }
    spin_unlock(&l->lock);
}

void larder_forget_all(struct larder *l) {
    if (!l) return;
    spin_lock(&l->lock);
    l->gen += LARDER_INVAL_RING + 1u;
    l->epoch++;
    l->forgets++;
    spin_unlock(&l->lock);
}

u64 larder_epoch(struct larder *l) {
    spin_lock(&l->lock);
    u64 e = l->epoch;
    spin_unlock(&l->lock);
    return e;
}

void larder_page_invalidate_range(struct larder *l, u64 qid_path,
                                  u64 first_idx, u64 last_idx) {
    if (!l) return;
    spin_lock(&l->lock);
    // Same event discipline as the whole-file form: a concurrent read-populate
    // of THIS file that observed pre-write content anywhere must be guarded
    // out (the range narrows the DROP set, not the guard -- an in-flight read
    // may span the written range).
    inval_log_locked(l, qid_path, /*hard=*/false);
    // Out-of-range pages stay linked AND valid -- the G1b range-scoped
    // write-through discipline (larder.h). A write names few pages and its file
    // may have the whole table: each by its key, not the file's chain.
    if (l->page && last_idx - first_idx < LARDER_RANGE_FINDS) {
        for (u64 left = last_idx - first_idx + 1u, i = first_idx; left; left--, i++) {
            struct larder_page_ent *e = page_key_slot_locked(l, qid_path, i, NULL);
            if (e) page_drop_locked(l, e);
        }
    } else if (l->page) {
        s32 next;
        for (s32 si = l->page_qhash[page_qbucket(l->page_qnbuckets, qid_path)]; si != -1; si = next) {
            struct larder_page_ent *e = &l->page[si];
            next = e->qnext;
            if (e->qid_path == qid_path && e->page_index >= first_idx && e->page_index <= last_idx)
                page_drop_locked(l, e);
        }
    }
    spin_unlock(&l->lock);
}

// FID-LIFECYCLE cached-open (docs/FID-LIFECYCLE-DESIGN.md section 3.3): the two
// PURE READERS the fidless open consults. Neither mutates cache state beyond
// the CLOCK ref bit (a coverage consult is a use), so the L1f-audited mutation
// surface (install / evict / invalidate / destroy) is untouched.
//
// Coverage rule: pages [0, ceil(size/PAGE)) of qid_path must ALL be resident at
// `cvers`, each holding content up to min(PAGE, size - i*PAGE). A mid-file page
// whose valid_len is short of the boundary (an msize-clamped populate -- CF-3
// client_max_read_count -- NOT an EOF) FAILS coverage; serving around it would
// be a hole. size == 0 is trivially covered (the empty-file 1-RT open).
static bool pages_cover_locked(struct larder *l, u64 qid_path, u32 cvers,
                               u64 size, u8 *out, const struct larder_who *who) {
    u64 npages = (size + LARDER_PAGE_SIZE - 1u) / LARDER_PAGE_SIZE;
    for (u64 i = 0; i < npages; i++) {
        struct larder_page_ent *e = page_find_locked(l, qid_path, i);
        if (!e || !(e->own ? own_serves(e, who) : e->cvers == cvers)) return false;
        u64 need64 = size - i * LARDER_PAGE_SIZE;
        u32 need   = (need64 >= LARDER_PAGE_SIZE) ? LARDER_PAGE_SIZE : (u32)need64;
        if (e->valid_len < need) return false;
        e->ref = true;
        if (out)
            larder_pagecopy(out + i * LARDER_PAGE_SIZE, page_bytes(e), need);
    }
    return true;
}

bool larder_pages_cover(struct larder *l, u64 qid_path, u32 cvers, u64 size) {
    return larder_pages_cover_who(l, qid_path, cvers, size, &larder_by_number);
}

bool larder_pages_cover_who(struct larder *l, u64 qid_path, u32 cvers, u64 size,
                            const struct larder_who *who) {
    if (!l || !who) return false;
    spin_lock(&l->lock);
    bool ok = pages_cover_locked(l, qid_path, cvers, size, NULL, who);
    spin_unlock(&l->lock);
    return ok;
}

bool larder_pages_snapshot(struct larder *l, u64 qid_path, u32 cvers,
                           u64 size, u8 *out, u64 seq0) {
    return larder_pages_snapshot_who(l, qid_path, cvers, size, out, seq0,
                                     &larder_by_number);
}

bool larder_pages_snapshot_who(struct larder *l, u64 qid_path, u32 cvers,
                               u64 size, u8 *out, u64 seq0,
                               const struct larder_who *who) {
    if (!l || !who) return false;
    if (size > 0 && !out) return false;
    spin_lock(&l->lock);
    // The GEN WITNESS (B1-audit F1): the two-party invalidate-vs-snapshot
    // serialization below is not enough on its own -- a THIRD actor holding
    // a fid opened before a concurrent own-write can re-populate the just-
    // invalidated pages with POST-write bytes tagged the OLD cvers (the
    // populate tags with the reading fid's open-time qid.vers), re-satisfying
    // coverage at `cvers` and minting a torn snapshot (post-write bytes at
    // the pre-write size/attr -- a view no fresh RPC could return, an I-38
    // NoWrongRead violation). `seq0` is the caller's gen capture from BEFORE
    // its coverage decision (the cached-open hint / the pre-RPC refill).
    // G4-scoped to THIS file: the hole is an own-write to qid_path (whose
    // invalidate logs qid_path); another file's event cannot stale this
    // file's pages or re-satisfy its coverage, so it no longer fails the
    // snapshot (the global form killed cached-opens under unrelated write
    // churn). Fail-safe on ring overflow, as everywhere.
    if (inval_hits_locked(l, seq0, qid_path)) {
        l->co_misses++;
        spin_unlock(&l->lock);
        return false;
    }
    // ONE lock hold over the whole verify-and-copy: a concurrent own-write
    // invalidate either precedes this (its unlink fails page_find -> coverage
    // FALSE; the gen witness above catches the repopulated-stale case) or
    // follows the entire copy -- the snapshot is atomically the open-time
    // content at `cvers` (the fs_cache.tla Open linearization).
    bool ok = pages_cover_locked(l, qid_path, cvers, size, out, who);
    if (ok) l->co_snapshots++; else l->co_misses++;
    spin_unlock(&l->lock);
    return ok;
}

// The pages are spare until they are free: the reclaim finds the session while it has any, and waits
// for those that are on their way.
static u32 larder_give_step(struct larder *l) {
    void *leaving = NULL;
    capacity_step_begin();
    const u32 got = larder_give_back(l, LARDER_GIVE_MAX, &leaving);
    leaving_free(l->pooled, leaving);
    capacity_step_end();
    return got;
}

// Everything is taken off under the lock and freed behind it: that wipes up to the whole cache.
void larder_destroy(struct larder *l) {
    if (!l) return;
    while (larder_give_step(l) != 0u && __atomic_load_n(&l->page_bufs, __ATOMIC_RELAXED) != 0u)
        sched_loop_offer(SCHED_LOOP_STRIDE - 1u);
    pooled_leave(l);
    struct { void *at; size_t bytes; } tables[7];
    u32 n = 0;
    spin_lock(&l->lock);
    if (l->attr) {
        tables[n].at = l->attr;        tables[n++].bytes = (size_t)l->attr_cap * sizeof(*l->attr);
        tables[n].at = l->attr_hash;   tables[n++].bytes = (size_t)l->attr_nbuckets * sizeof(s32);
        l->attr = NULL; l->attr_hash = NULL;
        l->attr_cap = 0; l->attr_nbuckets = 0;
        l->attr_used = 0; l->attr_hand = 0;
    }
    if (l->dentry) {
        tables[n].at = l->dentry;      tables[n++].bytes = (size_t)l->dentry_cap * sizeof(*l->dentry);
        tables[n].at = l->dentry_hash; tables[n++].bytes = (size_t)l->dentry_nbuckets * sizeof(s32);
        l->dentry = NULL; l->dentry_hash = NULL;
        l->dentry_cap = 0; l->dentry_nbuckets = 0;
        l->dentry_used = 0; l->dentry_hand = 0;
    }
    if (l->page) {
        tables[n].at = l->page;        tables[n++].bytes = (size_t)l->page_cap * sizeof(*l->page);
        tables[n].at = l->page_hash;   tables[n++].bytes = (size_t)l->page_nbuckets * sizeof(s32);
        tables[n].at = l->page_qhash;  tables[n++].bytes = (size_t)l->page_qnbuckets * sizeof(s32);
        l->page = NULL;
        l->page_hash = NULL;
        l->page_qhash = NULL;
        l->page_cap = 0;
        l->page_nbuckets = 0;
        l->page_qnbuckets = 0;
        l->page_used = 0;
        l->page_free = -1;
        l->page_hand = -1;
        page_bufs_set(l, 0);
    }
    spin_unlock(&l->lock);
    for (u32 i = 0; i < n; i++) mem_free(l, tables[i].at, tables[i].bytes);
}
