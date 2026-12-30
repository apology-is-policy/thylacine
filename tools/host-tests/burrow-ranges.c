// The calls over a range of memory, held against a shadow of what every address should
// hold. kernel/burrow.c, vma.c, pagemap.c, addrspace.c and retain.c are the tree's own, compiled
// for the host by tools/test-burrow-ranges.py; this file is the rest of the kernel to them.
//
// Such a call lets the space's lock go as it works (ARCH 8.12), and then the space belongs
// to anybody. So at every pause the test looks at everything and lets random other calls
// run, up to six deep. What it asks:
//
//   - a range that is unmapped or mapped over is there whole, or gone whole;
//   - a refused call changed nothing, and so did a thread that died before its hold;
//   - every page and its charge are given back once, and only what a mapping or an unmap
//     in progress names is resident (NoOrphan);
//   - shared memory is paid for by one space, and by a sharer for its leaves, through the
//     payer's death; what is dead is paid for by nobody, even before it is freed;
//   - an eager block is paid for once by the space that made it, to its last piece or
//     handle, and once by each fork that has it, to that one's last piece;
//   - one unmap at a time has more than a piece still to give back, and when it returns what
//     nothing else holds is free, whoever helped, or it was told to die while one still did;
//   - memory that is lent, and a device's buffer, are paid for by the account of whoever maps
//     them, once however many mappings, pieces and spaces that is, until the call that takes
//     the last away returns;
//   - no leaf names a page that is gone, writes into a page that a fork shares (but for a
//     child that is being discarded), or admits more than its mapping;
//   - what sends its leaves ahead lets the lock go after 256 of them, and not before;
//   - a commit puts in all of its range, in pieces of 256 pages, or is refused; it takes for
//     that what the touches would and not a page more, in one payment; what it holds meanwhile
//     is paid for and is nobody else's; refused, it had charged the space for no moment;
//   - memory that a call makes with its leaves has all of them, piece by piece and whatever a
//     sibling has cut from it meanwhile; refused, nothing of it is left, and what a sibling
//     has put between its pieces is;
//   - a space that a fork copies stands still: a call that would change it, or a touch that
//     needs a leaf, changes nothing. A store through a leaf that is still there goes on, and
//     the child has the memory as it is at the copy's end;
//   - a fork pauses once for 256 mappings and pages, and one that fails leaves no trace;
//   - alone, no hold of the lock takes more than a piece: 256 leaves, pages or mappings.
//     (But one that is refused a struct for a part of a mapping releases that part itself.)
//
// One thread, no page tables, no touch of a device's buffer, no code, and no files (burrow-files.c). Usage: SEED ROUNDS [alone]

#define WINDOWS
#define COMMITS
#define BLOCKS
#include "burrow-machine.h"
#include <thylacine/dma_handle.h>

#define WIN_LO   0x100000000ull         // the window every mapping is in
#define WIN      2600u                  // its pages
#define WIN_HI   (WIN_LO + (u64)WIN * PAGE_SIZE)
#define SPACES   3
#define DEPTH    6                      // calls inside calls
#define PINS     8
#define STEPS    120                    // calls in a round
#define HOLD_MAX (SCHED_LOOP_STRIDE + 16u)

// ---- No files -------------------------------------------------------------------------

void spoor_clunk(struct Spoor *c)  { (void)c; FAIL("spoor_clunk was called"); }
int image_cache_reclaim_dev(int dc, u64 devno) { (void)dc; (void)devno; FAIL("the image cache was asked"); return 0; }
void image_cache_reclaim_unnamed(int dc, u64 devno) { (void)dc; (void)devno; FAIL("the image cache was asked"); }
void capacity_spare_moved(u32 was, u32 now) { (void)was; (void)now; FAIL("a page was called spare"); }
void capacity_spare_taken(void) { FAIL("a page was called spare"); }
static void spare_page_goes(void) { FAIL("a page was called spare"); }
void spoor_keep(struct Spoor *c)   { (void)c; FAIL("spoor_keep was called"); }
void spoor_unkeep(struct Spoor *c) { (void)c; FAIL("spoor_unkeep was called"); }

// ---- The spaces, their leaves, and the shadow -----------------------------------------

enum kind { NOTHING, LAZY, EAGER, SHARED, COMMON, GUARD, WINDOW };   // SHARED: lent; COMMON: a fork's too
struct want { enum kind kind; u32 word; };      // what an address holds: the last word written
struct leaf { struct page *page; bool writes; };

static struct Proc *g_proc[SPACES];
static struct want  g_want[SPACES][WIN];
static struct leaf  g_leaf[SPACES][WIN];
static u32          g_count_bias[SPACES];       // to stand just below PROC_VMA_MAX
static u32          g_word;
static struct Burrow *g_server;                 // what a waterhole or a weave would share in, or NULL
static struct { struct Burrow *burrow; int space; } g_pin[PINS];

// Who pays for an eager block: the space that attached it, or a fork that has it too
// (`copy`). Kept here, for what the kernel writes down is what is in question.
static struct { struct Burrow *burrow; int space; u32 pages; bool copy; } g_block[4096];
static u32 g_nblocks;
static void block(struct Burrow *b, int s, bool copy) {
    u32 k = 0;
    while (k < g_nblocks && g_block[k].burrow) k++;
    if (k == sizeof(g_block) / sizeof(g_block[0])) FAIL("too many blocks");
    if (k == g_nblocks) g_nblocks++;
    g_block[k].burrow = b;
    g_block[k].space  = s;
    g_block[k].pages  = (u32)burrow_backing_pages(b->size);
    g_block[k].copy   = copy;
}
// Its address may soon be that of memory of another kind, which nobody pays for as a block.
static void block_gone(const void *p) {
    for (u32 k = 0; k < g_nblocks; k++) if (g_block[k].burrow == p) g_block[k].burrow = NULL;
}

static u64 addr(u32 i)  { return WIN_LO + (u64)i * PAGE_SIZE; }
static u32 index_(u64 va) { return (u32)((va - WIN_LO) / PAGE_SIZE); }
static void want(int s, u64 lo, u64 hi, enum kind kind) {
    for (u64 va = lo; va < hi; va += PAGE_SIZE) g_want[s][index_(va)] = (struct want){ kind, 0 };
}
static int space_of(const struct AddrSpace *as) {
    for (int s = 0; s < SPACES; s++) if (g_proc[s] && g_proc[s]->as == as) return s;
    return -1;
}

static void leaf_out(int s, u32 i) {
    if (!g_leaf[s][i].page) return;
    g_leaves_of[g_leaf[s][i].page - _g_struct_pages]--;
    g_leaf[s][i].page = NULL;
}
static void leaf_in(int s, u32 i, struct page *pg, bool writes) {
    leaf_out(s, i);
    g_leaf[s][i] = (struct leaf){ pg, writes };
    g_leaves_of[pg - _g_struct_pages]++;
}
static long leaves_out(struct AddrSpace *as, u64 lo, u64 hi, bool waits) {
    const int s = space_of(as);
    long n = 0;
    if (s < 0) return 0;
    for (u32 i = index_(lo < WIN_LO ? WIN_LO : lo); i < WIN && addr(i) < hi; i++) {
        if (!g_leaf[s][i].page) continue;
        if (!waits) g_unwaited[g_leaf[s][i].page - _g_struct_pages] = g_wait_epoch;
        leaf_out(s, i);
        n++;
        cost(LEAVES);
    }
    return n;
}
long mmu_uninstall_user_range(struct AddrSpace *as, u64 lo, u64 hi) { return leaves_out(as, lo, hi, true); }
long mmu_clear_user_range(struct AddrSpace *as, u64 lo, u64 hi, struct user_clear *c) {
    const long n = leaves_out(as, lo, hi, false);
    if (n > 0) c->waits = g_wait_owed = true;
    return n;
}
void mmu_clear_end(struct user_clear *c) { c->waits = g_wait_owed = false; g_wait_epoch++; }
u64  mmu_reclaim_tables(struct AddrSpace *as, u64 lo, u64 hi, u32 steps) { FAIL("no table was kept"); }

// Asked once for each mapping that a call sends leaves of ahead: PASSED counts them.
static u32 g_walked;                    // pages looked at for this piece
u64 mmu_leaves_end(struct AddrSpace *as, u64 lo, u64 hi, struct leaf_budget *left) {
    const int s = space_of(as);
    if (s < 0) return hi;
    cost(PASSED);
    for (u32 i = index_(lo < WIN_LO ? WIN_LO : lo); i < WIN && addr(i) < hi; i++) {
        if (left->steps == 0) return addr(i);
        left->steps--;
        g_walked++;
        if (!g_leaf[s][i].page) continue;
        if (left->leaves == 0) return addr(i);
        left->leaves--;
    }
    return hi;
}

static u32 leaves_in(int s) {
    u32 n = 0;
    for (u32 i = 0; i < WIN; i++) n += g_leaf[s][i].page != NULL;
    return n;
}

static bool busy(int s);
static bool stocks_of(int s, u32 *charged);
static bool forks_beside(int s);
static enum kind kind_of(const struct Vma *v) {
    if (!v->burrow)                     return GUARD;
    if (v->flags & VMA_FLAG_SHARED_IN)  return SHARED;
    switch (v->burrow->type) {
    case BURROW_TYPE_ANON:        return EAGER;
    case BURROW_TYPE_ANON_SHARED: return COMMON;
    case BURROW_TYPE_DMA:         return WINDOW;
    default:                      return LAZY;
    }
}

static bool unmap_waits(const struct Rendez *r) {
    for (int s = 0; s < SPACES; s++) if (g_proc[s] && unmap_of(g_proc[s]->as, r)) return true;
    return false;
}

// A space's list of what it pays for names nothing that is dead: at every offer of the CPU,
// which a sleeper may have.
static void offered(void);
static void look_at_records(void) {
    for (int s = 0; s < SPACES; s++) {
        if (!g_proc[s]) continue;
        for (struct Burrow *b = g_proc[s]->as->paid_burrows; b; b = b->paid_next)
            if (!b->handle_count && !b->mapping_count) FAIL("space %d pays for what is dead", s);
    }
    offered();
}

// The accounts against the mappings that have a claim. An unmap in progress may still pay
// for what it took.
static void look_at_claims(const char *when) {
    bool ending = false;
    u64 whole = 0;
    static struct retain_unit **claimed[2 * WIN];
    u32 n = 0;
    for (int a = 0; a < PROGRAMS; a++) {
        u64 must = 0;
        const u32 mine = n;
        bool ends = false;
        for (int s = a; s < SPACES; s += PROGRAMS) {
            if (!g_proc[s]) continue;
            ends |= busy(s);
            for (struct Vma *v = g_proc[s]->as->vmas; v; v = v->next) {
                if (kind_of(v) != SHARED && kind_of(v) != WINDOW) continue;
                const struct retainee r = burrow_retainee(v->burrow);
                u32 k = mine, other = 0;
                while (k < n && claimed[k] != r.slot) k++;
                if (k < n) continue;
                while (other < mine && claimed[other] != r.slot) other++;
                claimed[n++] = r.slot;
                must += r.pages;
                if (other == mine) whole += r.pages;
            }
        }
        const u64 pays = g_account[a].used[CLASS_RETAIN];
        if (pays < must || (pays > must && !ends))
            FAIL("%s: program %d pays for %llu pages by claims, and maps %llu", when, a, pays, must);
        ending |= ends;
    }
    const u64 pays = g_account[PROGRAMS].used[CLASS_RETAIN];
    if (pays < whole || (pays > whole && !ending))
        FAIL("%s: the session pays for %llu pages by claims, and maps %llu", when, pays, whole);
}

static struct page *page_at(const struct Vma *v, u64 va) {
    if (!v->burrow || v->burrow->type == BURROW_TYPE_DMA) return NULL;
    const size_t slot = (size_t)((v->burrow_offset + (va - v->vaddr_start)) / PAGE_SIZE);
    return v->burrow->type == BURROW_TYPE_ANON ? v->burrow->pages + slot
                                               : pagemap_get(&v->burrow->pm, slot);
}

// Each Burrow that a mapping names, or that something leaving still names.
static struct Burrow *g_seen[2 * WIN];
static u32 g_nseen;
static bool seen(struct Burrow *b) {
    for (u32 i = 0; i < g_nseen; i++) if (g_seen[i] == b) return true;
    return false;
}
static void see(struct Burrow *b) { if (b && !seen(b)) g_seen[g_nseen++] = b; }

static void count_mapping(const struct Vma *v, const struct Burrow *b, u32 *resident) {
    if (v->burrow != b) return;
    for (u64 va = v->vaddr_start; va < v->vaddr_end; va += PAGE_SIZE) if (page_at(v, va)) (*resident)++;
}

static u32 look_at_mappings(int s, const char *when, u32 *shared_in, u32 *pays) {
    static bool covered[WIN];
    u32 n = 0;
    u64 end = 0;
    for (u32 i = 0; i < WIN; i++) covered[i] = false;
    for (struct Vma *v = g_proc[s]->as->vmas; v; v = v->next, n++) {
        if (v->vaddr_start < end || v->vaddr_end <= v->vaddr_start) FAIL("%s: the list is out of order", when);
        if (v->next && v->next->prev != v)                          FAIL("%s: the list's links differ", when);
        // The last walk of a copy flags them, and it pauses too. Nobody asks until it has ended.
        const u32 alike = VMA_FLAG_WHOLE | (g_proc[s]->as->copying ? 0 : VMA_FLAG_COW);
        if (v->next && v->burrow && v->next->burrow == v->burrow && ((v->next->flags ^ v->flags) & alike))
            FAIL("%s: two pieces of one mapping are not alike", when);
        end = v->vaddr_end;
        see(v->burrow);
        const enum kind kind = kind_of(v);
        const bool pays_whole = kind == COMMON && vma_pays(v);
        if (kind == SHARED) *shared_in += vma_shared_in_pages(v);
        if (pays_whole && !burrow_payer_is(v->burrow, g_proc[s]->as))
            FAIL("%s: space %d has a payer's mapping of what another pays", when, s);
        for (u64 va = v->vaddr_start; va < v->vaddr_end; va += PAGE_SIZE) {
            const u32 i = index_(va);
            const struct want *w = &g_want[s][i];
            const struct leaf *l = &g_leaf[s][i];
            struct page *pg = page_at(v, va);
            const u32 word = pg ? (u32)words(pg)[0] : 0;
            covered[i] = true;
            if (kind != w->kind) FAIL("%s: space %d page %u is of kind %d, not %d", when, s, i, kind, w->kind);
            if (kind != SHARED && kind != COMMON && word != w->word)
                FAIL("%s: space %d page %u holds %x, not %x", when, s, i, word, w->word);
            if (!l->page) continue;
            if (kind == COMMON && !pays_whole) (*pays)++;
            if (l->page != pg) FAIL("%s: space %d leaf %u names another page", when, s, i);
            if (!(v->prot & VMA_PROT_READ) || (l->writes && !(v->prot & VMA_PROT_WRITE)))
                FAIL("%s: space %d leaf %u admits more than its mapping", when, s, i);
            if (l->writes && kind == LAZY && pg->cow_share != 1 && !forks_beside(s))
                FAIL("%s: space %d leaf %u writes into a page that a fork shares", when, s, i);
        }
    }
    for (u32 i = 0; i < WIN; i++) {
        if (covered[i]) continue;
        if (g_want[s][i].kind != NOTHING) FAIL("%s: space %d page %u is gone", when, s, i);
        if (g_leaf[s][i].page)            FAIL("%s: space %d leaf %u has no mapping", when, s, i);
    }
    return n;
}

static bool is_made(const struct Burrow *b);
static void look(int s, const char *when) {
    struct AddrSpace *as = g_proc[s]->as;
    u32 shared_in = 0, pays = 0;
    g_nseen = 0;
    const u32 n = look_at_mappings(s, when, &shared_in, &pays);
    u32 longer = 0, common = 0;
    for (struct Vma *v = as->vmas; v; v = v->next) common += kind_of(v) == COMMON;
    if (as->shared_maps != common) FAIL("%s: shared_maps is %u, the list has %u", when, as->shared_maps, common);
    for (struct vma_gone *g = as->leaving; g; g = g->next) {
        u32 left = 0;
        for (struct Vma *v = g->leaving; v; v = v->next) {
            if (v->flags & VMA_FLAG_SHARED_IN) shared_in += vma_shared_in_pages(v);     // to its end
            if (kind_of(v) == WINDOW) FAIL("%s: a device window leaves", when);
            see(v->burrow);
            u32 pages = 0;
            for (u64 va = v->vaddr_start; kind_of(v) == LAZY && va < v->vaddr_end; va += PAGE_SIZE)
                pages += page_at(v, va) != NULL;
            left += pages ? pages : 1u;
        }
        longer += left > SCHED_LOOP_STRIDE;
    }
    if (longer > 1) FAIL("%s: %u long unmaps give back at once", when, longer);
    for (struct Burrow *b = as->paid_burrows; b; b = b->paid_next) pays += b->payer_charge_pages;
    for (u32 k = 0; k < g_nseen; k++) {
        struct Burrow *b = g_seen[k];
        u32 resident = 0;
        if (b->type != BURROW_TYPE_ANON_LAZY) continue;
        for (struct Vma *v = as->vmas; v; v = v->next) count_mapping(v, b, &resident);
        for (struct vma_gone *g = as->leaving; g; g = g->next)
            for (struct Vma *v = g->leaving; v; v = v->next) count_mapping(v, b, &resident);
        pays += burrow_lazy_footprint(b);
        if (resident != pagemap_resident(&b->pm))
            FAIL("%s: an orphan: %u pages resident, %u of them named", when,
                 (u32)pagemap_resident(&b->pm), resident);
    }
    for (u32 k = 0; k < g_nblocks; k++) {
        if (!g_block[k].burrow || g_block[k].space != s) continue;
        bool has = seen(g_block[k].burrow);
        for (u32 q = 0; q < PINS && !g_block[k].copy; q++) has |= g_pin[q].burrow == g_block[k].burrow;
        has |= !g_block[k].copy && is_made(g_block[k].burrow);
        if (has) pays += g_block[k].pages;
        else     g_block[k].burrow = NULL;
    }
    if (as->vma_count != n + g_count_bias[s]) FAIL("%s: vma_count is %u, the list has %u", when, as->vma_count, n);
    if (as->shared_map_pages != shared_in)    FAIL("%s: %u pages shared in, %u counted", when, shared_in, as->shared_map_pages);
    const bool known = stocks_of(s, &pays);
    if (known ? as->page_count != pays : as->page_count < pays)
        FAIL("%s: space %d pays for %u pages, holds %u", when, s, as->page_count, pays);
    if (addrspace_overrefunds())              FAIL("%s: a charge was given back twice", when);
    look_at_claims(when);
}

// ---- Calls in progress ----------------------------------------------------------------

// COMMIT looks at its range, and then puts it in: `taken` since it has begun to. FILL gives new
// memory its leaves. `of`: what the call has made, if that goes again when it is refused.
enum what { UNMAP, RELEASE, MAP_OVER, PROTECT, FORK, COMMIT, FILL };
struct call {
    int space;
    enum what what;
    u64 lo, hi, at;
    u32 leaving, pauses;
    bool taken;
    const struct Thread *by;
    const struct user_stock *stock;
    const struct Burrow *of;
    u32 undoing;                        // calls beneath it that were
    bool lent;                          // the kernel takes it back
    bool undone, left;                  // the call has taken some of `of` out; some was there at the last gap
};
static struct call g_call[2 * DEPTH];
static bool g_made[2 * DEPTH][WIN];     // where `of` was when the lock went last
static int  g_depth;
static bool g_alone, g_quiet;           // no sibling has a turn: never, or not now
static bool g_forked[SPACES];           // some fork of it, or that made it, lives
static u64  g_stores, g_copy_pauses, g_blocks_forked, g_claims, g_windows, g_ended_inside, g_calls, g_pauses, g_gaps, g_joins, g_forks, g_refused, g_died;

static void any_call(void);
static void meddle(void);
static void refused_beside(void);
static bool g_aims;                     // the next range is that of the call beneath
static bool g_refuse;                   // the next copy is refused

// What the commits in progress in space `s` have charged it for and not put in yet. False
// when one of them has not shown its stock.
// The calls that were refused and undo what they made hold copies off, and have no stock any more.
static u32 undoing(int s) {
    const struct AddrSpace *as = g_proc[s]->as;
    return as->copy_holds - (g_held == as);
}
static bool stocks_of(int s, u32 *charged) {
    bool known = true;
    u32 undo = undoing(s);
    for (int i = g_depth - 1; i >= 0; i--) {
        if (g_call[i].space != s) continue;
        const bool undone = g_call[i].of && undo > g_call[i].undoing;
        if (g_call[i].of) undo = g_call[i].undoing;     // a block's fill has no stock, and may undo too
        if (undone || g_call[i].what != COMMIT) continue;
        if (g_call[i].stock) *charged += g_call[i].stock->charged;
        else                 known = false;
    }
    return known;
}

static u32 unmaps_in(const struct AddrSpace *as) {
    u32 n = 0;
    for (struct vma_gone *g = as->leaving; g; g = g->next) n++;
    return n;
}
// Whether a fork of the space is at work and its copy is not running. One that failed gives
// the pages back that its child had, while siblings go on: such a page has two holders for a
// moment, and a sibling writes to it. Nobody ever runs in that child.
static bool forks_beside(int s) {
    for (int i = 0; i < g_depth; i++)
        if (g_call[i].what == FORK && g_call[i].space == s && g_proc[s]->as->copying != g_call[i].by) return true;
    return false;
}
static bool forks_in(int s) {
    for (int i = 0; i < g_depth; i++) if (g_call[i].what == FORK && g_call[i].space == s) return true;
    return false;
}
static struct call *enter(int s, enum what what, u64 lo, u64 hi) {
    g_call[g_depth] = (struct call){ .space = s, .what = what, .lo = lo, .hi = hi, .at = lo,
                                     .leaving = unmaps_in(g_proc[s]->as), .by = g_thread };
    g_walked = 0;
    return &g_call[g_depth++];
}
static void leave(int rc) {
    g_depth--;
    g_dying = false;
    if (rc == -(int)T_E_IO) g_died++;
    else if (rc != 0)       g_refused++;
}
static bool is_made(const struct Burrow *b) {
    for (int i = 0; i < g_depth; i++) if (g_call[i].of == b) return true;
    return false;
}
static bool held_beneath(void) { return g_depth && undoing(g_call[g_depth - 1].space) > 0; }
static void made_there(const struct call *c) {
    bool *made = g_made[c - g_call];
    for (u32 i = index_(c->lo); addr(i) < c->hi; i++) made[i] = false;
    for (const struct Vma *v = g_proc[c->space]->as->vmas; v; v = v->next)
        for (u64 va = v->vaddr_start; v->burrow == c->of && va < v->vaddr_end; va += PAGE_SIZE) made[index_(va)] = true;
}
// Refused, the call takes out what it had made, and nothing else.
static void made_gone(struct call *c) {
    for (u32 i = index_(c->lo); addr(i) < c->hi; i++) {
        if (!g_made[c - g_call][i] || vma_lookup(g_proc[c->space], addr(i))) continue;
        g_want[c->space][i] = (struct want){ NOTHING, 0 };
        c->undone = true;
    }
    c->left = false;
    for (const struct Vma *v = g_proc[c->space]->as->vmas; v; v = v->next) c->left |= v->burrow == c->of;
}
// Has every page of [lo, hi) that is left of what the call makes its leaf, with its rights?
static void is_filled(const struct call *c, u64 lo, u64 hi) {
    for (const struct Vma *v = g_proc[c->space]->as->vmas; v; v = v->next) {
        if (v->burrow != c->of || !v->prot) continue;
        for (u64 va = v->vaddr_start > lo ? v->vaddr_start : lo; va < v->vaddr_end && va < hi; va += PAGE_SIZE) {
            const struct leaf *l = &g_leaf[c->space][index_(va)];
            if (!l->page || l->writes != ((v->prot & VMA_PROT_WRITE) != 0)) FAIL("page %u was made without its leaf", index_(va));
        }
    }
}
static struct call *make(int s, enum what what, u64 lo, u64 hi, const struct Burrow *of) {
    struct call *c = enter(s, what, lo, hi);
    c->of      = of;
    c->undoing = undoing(s);
    made_there(c);
    return c;
}
static u64 g_filled, g_unmade, g_taken_back;
static void made(struct call *c, int rc) {
    if (rc == -(int)T_E_NOMEM) {
        made_gone(c);
        for (const struct Vma *v = g_proc[c->space]->as->vmas; v; v = v->next)
            if (v->burrow == c->of) FAIL("a call was refused, and a piece of what it made is left");
        g_unmade++;
    } else if (rc != 0 && rc != -(int)T_E_IO) {
        FAIL("a call that makes memory answers %d", rc);
    } else if (c->undone && rc == 0) {
        FAIL("a call takes out what it made, and answers that it is there");
    } else if (c->undone && !c->left) {
        FAIL("a call has taken out all that it made, and answers that some stands");
    }
    g_filled += rc == 0;
}
static void released(struct call *c, u64 upto) {
    for (u64 va = c->at; va < upto; va += PAGE_SIZE)
        if (g_want[c->space][index_(va)].kind == LAZY) g_want[c->space][index_(va)].word = 0;
    c->at = upto;
}
static void taken(struct call *c) {
    if (c->taken) return;
    c->taken = true;
    want(c->space, c->lo, c->hi, NOTHING);
}

// What finding the leaves of the piece up to `at` cost: 256 for each mapping, whether its
// leaves go or not, and one for each page looked at.
#define STEPS_MAX (SCHED_LOOP_STRIDE * MMU_EMPTY_TABLE_STEPS)
static u32 steps_to(const struct AddrSpace *as, const struct call *c, u64 at) {
    u32 n = g_walked;
    for (const struct Vma *v = as->vmas; v && v->vaddr_start < at; v = v->next)
        if (v->vaddr_end > c->at) n += MMU_EMPTY_TABLE_STEPS;
    return n;
}

// Can every page of [lo, hi) that is still plain be written?
static void is_put_in(const struct call *c, u64 lo, u64 hi) {
    for (struct Vma *v = vma_next_overlap_in(g_proc[c->space]->as, lo, hi); v && v->vaddr_start < hi; v = v->next) {
        if (kind_of(v) != LAZY || !(v->prot & VMA_PROT_WRITE) || (c->of && v->burrow != c->of)) continue;
        for (u64 va = v->vaddr_start > lo ? v->vaddr_start : lo; va < v->vaddr_end && va < hi; va += PAGE_SIZE)
            if (!g_leaf[c->space][index_(va)].page || !g_leaf[c->space][index_(va)].writes)
                FAIL("a commit has passed page %u, which no write is admitted to", index_(va));
    }
}

// The lock is free: at a pause (`at`) the range is as it was, or released up to there; at a
// gap (0) an unmap gives back what it took, and nothing of the range is there, or it
// helps another before its own hold, and all of it is.
static void paused(struct AddrSpace *as, u64 at) {
    struct call *c = &g_call[g_depth - 1];
    if (g_locks)                  FAIL("a pause under a lock");
    if (space_of(as) != c->space) FAIL("a pause of another space's");
    if (c->of && !at) {                 // it waits for another's unmap, or is refused and undoes
        c->stock = NULL;
        made_gone(c);
        g_gaps++;
    } else if (c->what == FILL) {
        if (at != c->at + (u64)SCHED_LOOP_STRIDE * PAGE_SIZE || at >= c->hi) FAIL("a fill's piece is of another size");
        is_filled(c, c->at, at);
        c->at = at;
        g_pauses++;
    } else if (c->what == COMMIT) {
        if (at <= c->at && !c->taken) { c->taken = true; c->at = c->lo; }
        if (at != c->at + (u64)SCHED_LOOP_STRIDE * PAGE_SIZE || at >= c->hi) FAIL("a commit's piece is of another size");
        if (c->taken) is_put_in(c, c->at, at);
        c->at = at;
        g_pauses++;
    } else if (at) {
        if (c->what == FORK)            FAIL("a fork sends leaves ahead");
        if (c->taken)                   FAIL("a pause before the hold, after it");
        if (at <= c->at || at >= c->hi) FAIL("a piece that goes nowhere");
        const u32 steps = steps_to(as, c, at);
        if (c->what != RELEASE && steps > STEPS_MAX) FAIL("a pause after %u steps", steps);
        if (c->what != RELEASE && g_hold[LEAVES] != SCHED_LOOP_STRIDE && steps + MMU_EMPTY_TABLE_STEPS < STEPS_MAX)
            FAIL("a pause after %u leaves and %u steps", g_hold[LEAVES], steps);
        if (g_hold[PASSED] > SCHED_LOOP_STRIDE) FAIL("a pause after %u mappings", g_hold[PASSED]);
        if (c->what == RELEASE) released(c, at);
        else                    c->at = at;
        g_pauses++;
    } else {
        const bool its_own = unmaps_in(as) > c->leaving;
        if (c->what == UNMAP && its_own)                  taken(c);
        else if (c->taken && !its_own)                    FAIL("an unmap gives back what it no longer has");
        else if (c->what == RELEASE || c->what == PROTECT) FAIL("a call that takes nothing gives back");
        else                                              c->at = c->lo;   // its leaves go after this wait
        g_gaps++;
    }
    look(c->space, at ? "at a pause" : "at a gap");
    if (!g_alone && !g_quiet && g_depth < DEPTH) {
        siblings(4, any_call);
        if (c->of || c->lent) siblings(5, meddle);
        if (c->what == UNMAP && c->taken && !at) siblings(4, refused_beside);
    }
    if (c->of) made_there(c);
    g_walked = 0;
}

// The lock is free in the middle of a fork's copy.
static void copied(struct AddrSpace *as) {
    struct call *c = &g_call[g_depth - 1];
    if (g_locks)                                     FAIL("a copy pauses under a lock");
    if (c->what != FORK || space_of(as) != c->space) FAIL("a copy of another space's");
    if (as->copying != g_thread)                     FAIL("two copies of a space at once");
    if (as->copy_holds)                              FAIL("a copy runs, and copies are held off");
    if (g_now < as->copy_rest_until)                 FAIL("a copy begins before its space has rested");
    for (struct vma_gone *g = as->leaving; g; g = g->next)
        if (g->leaving) FAIL("something leaves while the space is copied");
    look(c->space, "in a copy");
    c->pauses++;
    g_copy_pauses++;
    if (!g_alone && !g_quiet && g_depth < DEPTH) siblings(6, any_call);
    if (as->copying != g_thread)                     FAIL("two copies of a space at once");
}

static void touch(int s, u32 i, bool write);
static u64 room(int s, u64 length) {
    u64 va;
    return vma_find_gap(g_proc[s], length, WIN_LO, WIN_HI, &va) == 0 ? va : 0;
}

static u64 reserve(int s, u32 pages, u32 prot) {
    struct Proc *p = g_proc[s];
    const u64 length = (u64)pages * PAGE_SIZE;
    if (!addrspace_lock_change(p->as)) return 0;
    u64 va = room(s, length);
    if (va && vma_extend_anon_in(p->as, false, va, length, prot, WIN_LO, WIN_HI) == 0) {
        g_joins++;
    } else if (va) {
        struct Burrow *b = burrow_create_anon_lazy(length);
        if (!b || burrow_map(p, b, va, length, prot) != 0) va = 0;
        else vma_set_prot_max(vma_lookup(p, va), VMA_PROT_RW);
        if (b) burrow_unref(b);
    }
    spin_unlock(&p->as->lock);
    if (va) want(s, va, va + length, LAZY);
    return va;
}

static void attach(int s, u32 pages) {
    struct Proc *p = g_proc[s];
    const u64 length = (u64)pages * PAGE_SIZE;
    const u32 pays = (u32)burrow_backing_pages(length);
    spin_lock(&p->as->lock);
    const bool charged = addrspace_charge_pages(p->as, pays, false);
    spin_unlock(&p->as->lock);
    if (!charged) return;
    struct Burrow *b = burrow_create_anon(length, false);
    if (!addrspace_lock_change(p->as)) {
        addrspace_uncharge_pages(p->as, pays);
        if (b) burrow_unref(b);
        return;
    }
    const u64 va = b ? room(s, length) : 0;
    const bool mapped = va && burrow_map(p, b, va, length, VMA_PROT_RW) == 0;
    if (!mapped) {
        addrspace_uncharge_pages(p->as, pays);
        if (b) burrow_unref(b);
        spin_unlock(&p->as->lock);
        return;
    }
    burrow_charge_record(b, p, pays);
    block(b, s, false);
    want(s, va, va + length, EAGER);
    struct call *c = make(s, FILL, va, va + length, b);
    const int rc = burrow_fill(p, b, va, length);       // lets the lock go
    made(c, rc);
    if (rc == 0) is_filled(c, c->at, va + length);
    leave(rc);
    u32 refund = 0;                     // the handle may be the last there is of it
    (void)burrow_unref_settled(b, p, &refund);
    if (refund) addrspace_uncharge_pages(p->as, refund);
}

// The leaves of a run of pages (arch/arm64/mmu.c), or a part of them and then no table for more.
int mmu_install_user_run(struct AddrSpace *as, bool exempt, u64 vaddr,
                         const paddr_t *pa, u32 n, u32 prot, u32 mair_idx) {
    (void)exempt; (void)mair_idx;
    if (!g_locks) FAIL("leaves go in without the lock");
    const struct call *c = &g_call[g_depth - 1];
    const bool refused = g_no_room && rnd(c->at > c->lo ? 3 : g_no_room) == 0;    // most often in the middle
    for (u32 i = 0; i < (refused ? n / 2 : n); i++) {
        leaf_in(space_of(as), index_(vaddr) + i, _g_struct_pages + (pa[i] / PAGE_SIZE - _g_zone_base_pfn), (prot & VMA_PROT_WRITE) != 0);
        cost(PUT);
    }
    return refused ? -1 : 0;
}

// The page fault of anonymous memory (arch/arm64/fault.c).
static struct page *fault_page(struct AddrSpace *as, struct Burrow *b, size_t slot) {
    struct page *old = NULL, *pg = pagemap_get(&b->pm, slot);
    if (pg) return pg;
    if (!addrspace_charge_pages(as, 1, false)) return NULL;
    pg = alloc_user_pages(0, KP_ZERO, false);
    if (pg) {
        cow_page_set_sole(pg);
        if (pagemap_install(&b->pm, &b->lock, slot, pg, as, false, &old) == 0) return pg;
        free_pages(pg, 0);
    }
    addrspace_uncharge_pages(as, 1);
    return NULL;
}
static struct page *own_page(struct Burrow *b, size_t slot, struct page *shared, int s, u32 i) {
    struct page *pg = alloc_user_pages(0, KP_ZERO, false);
    if (!pg) return NULL;
    cow_page_set_sole(pg);
    if (!burrow_lazy_swap_slot(b, slot, shared, pg)) FAIL("a break lost its slot");
    leaf_out(s, i);
    if (cow_page_put(shared)) free_pages(shared, 0);
    return pg;
}
// That of shared anonymous memory: the page through the record, its leaf by the sharer.
static void adopt_if_due(struct AddrSpace *as, struct Vma *v) {
    if (vma_pays(v) || !burrow_payer_is(v->burrow, as)) return;
    const u32 leaves = leaves_in(space_of(as));
    vma_payer_adopt_in(as, v);
    if (leaves_in(space_of(as)) != leaves) FAIL("a hand-over took leaves out");
}
static void touch_common(int s, u32 i, struct Vma *v, size_t slot) {
    struct AddrSpace *as = g_proc[s]->as;
    struct Burrow *b = v->burrow;
    struct page *pg = pagemap_get(&b->pm, slot), *won = NULL;
    if (!pg) {
        if (!burrow_mint_charge(b, as, false, 1)) return;
        adopt_if_due(as, v);
        pg = alloc_user_pages(0, KP_ZERO, false);
        const int rc = pg ? burrow_record_install(b, as, slot, pg, false, &won) : -1;
        adopt_if_due(as, v);
        if (rc != 0) {
            if (pg) free_pages(pg, 0);
            burrow_mint_refund(b, 1);
            return;
        }
    }
    adopt_if_due(as, v);
    if (g_leaf[s][i].page) return;
    if (!vma_leaf_charge_in(as, v, false)) return;
    leaf_in(s, i, pg, (v->prot & VMA_PROT_WRITE) != 0);
}
// A store that a leaf admits: no fault, no lock, and no fork that could stop it.
static bool store(int s, u32 i) {
    const struct leaf *l = &g_leaf[s][i];
    if (!l->page || !l->writes) return false;
    if (g_want[s][i].kind == LAZY || g_want[s][i].kind == EAGER) {
        words(l->page)[0] = g_want[s][i].word = ++g_word;
        g_stores += g_proc[s]->as->copying != NULL;
    }
    return true;
}
static void touch(int s, u32 i, bool write) {
    struct Proc *p = g_proc[s];
    const u64 va = addr(i);
    if (write && rnd(8) && store(s, i)) return;
    if (!addrspace_lock_change(p->as)) return;
    struct Vma *v = vma_lookup(p, va);
    const bool may_write = v && (v->prot & VMA_PROT_WRITE);
    const size_t slot = v ? (size_t)((v->burrow_offset + (va - v->vaddr_start)) / PAGE_SIZE) : 0;
    if (v && (v->prot & VMA_PROT_READ) && kind_of(v) == COMMON) {
        touch_common(s, i, v, slot);
    } else if (v && (v->prot & VMA_PROT_READ) && (!write || may_write)) {
        const bool lazy = v->burrow->type == BURROW_TYPE_ANON_LAZY;
        struct page *pg = lazy ? fault_page(p->as, v->burrow, slot) : page_at(v, va);
        const bool shared = pg && (v->flags & VMA_FLAG_COW) && pg->cow_share > 1;
        if (shared && write) pg = own_page(v->burrow, slot, pg, s, i);
        if (pg) leaf_in(s, i, pg, may_write && (write || !shared));
        if (pg && write && !(v->flags & VMA_FLAG_SHARED_IN)) words(pg)[0] = g_want[s][i].word = ++g_word;
    }
    spin_unlock(&p->as->lock);
}

// The fault arm that a commit hands its stock (arch/arm64/fault.c). There are no page tables.
u32 mmu_tables_lacking(const struct AddrSpace *as, u64 va, u64 prev) { (void)as; (void)va; (void)prev; return 0; }
bool mmu_user_pte_admits(struct AddrSpace *as, u64 va, bool write, bool exec) {
    const struct leaf *l = &g_leaf[space_of(as)][index_(va)];
    return l->page && (l->writes || !write) && !exec;
}
bool userland_put_in(struct Proc *p, struct Vma *v, u64 va, struct user_stock *stock) {
    const int s = space_of(p->as);
    const u32 i = index_(va);
    struct call *c = &g_call[g_depth - 1];
    struct Burrow *b = v->burrow;
    const size_t slot = (size_t)((v->burrow_offset + (va - v->vaddr_start)) / PAGE_SIZE);
    struct page *pg = pagemap_get(&b->pm, slot), *won = NULL;
    if (!g_locks)                              FAIL("a page is put in without the lock");
    if (c->what != COMMIT || c->space != s)    FAIL("a page is put in, and no commit is under way");
    if (va < c->lo || va >= c->hi)             FAIL("a page is put in outside the range");
    c->stock = stock;
    if (g_leaf[s][i].page && g_leaf[s][i].writes) return true;
    if (!pg) {
        pg = user_stock_take(stock, true);
        if (!pg) FAIL("the stock has run out");
        cow_page_set_sole(pg);
        if (pagemap_install_from(&b->pm, &b->lock, slot, pg, stock, &won) != 0) FAIL("the stock has run out of nodes");
    } else if ((v->flags & VMA_FLAG_COW) && pg->cow_share > 1) {    // a fork that failed flags nothing
        struct page *copy = user_stock_take(stock, false);
        if (!copy) FAIL("the stock has run out of copies");
        words(copy)[0] = words(pg)[0];
        cow_page_set_sole(copy);
        if (!burrow_lazy_swap_slot(b, slot, pg, copy)) FAIL("a break lost its slot");
        leaf_out(s, i);
        if (cow_page_put(pg)) free_pages(pg, 0);
        pg = copy;
    }
    leaf_in(s, i, pg, true);
    cost(PUT);
    return true;
}

// ---- The calls themselves -------------------------------------------------------------

// A range, half of the time one that a mapping has.
static void range(int s, u64 *lo, u64 *hi) {
    // What the call beneath works on, or a part of it.
    const struct call *c = g_depth ? &g_call[g_depth - 1] : NULL;
    if (c && c->space == s && c->what != FORK && (g_aims || rnd(3) == 0)) {
        const u32 from = index_(c->lo), pages = index_(c->hi) - from;
        const bool whole = rnd(3) == 0;
        const u32 skip = !whole && rnd(3) ? rnd(pages) : 0;
        *lo = addr(from + skip);
        *hi = !whole && rnd(3) ? addr(from + skip + 1 + rnd(pages - skip)) : c->hi;
        return;
    }
    u32 at = rnd(WIN), n = 1 + rnd(rnd(4) ? 1400 : 20);
    struct Vma *v = g_proc[s]->as->vmas;
    if (v && rnd(2)) {
        for (u32 k = rnd(12); v->next && k > 0; k--) v = v->next;
        at = index_(v->vaddr_start);
        if (rnd(2)) n = (u32)((v->vaddr_end - v->vaddr_start) / PAGE_SIZE);
        if (at + n > WIN) n = WIN - at;
        if (rnd(4) == 0 && n > 3) { at++; n -= 2; }
    }
    if (at + n > WIN) n = WIN - at;
    *lo = addr(at);
    *hi = addr(at + n);
}

static void unmap_range(int s, u64 lo, u64 hi) {
    struct call *c = enter(s, UNMAP, lo, hi);
    const int rc = burrow_detach_range(g_proc[s], lo, hi - lo);
    if (rc == 0)       taken(c);
    else if (c->taken) FAIL("an unmap was refused (%d) after it took its range", rc);
    leave(rc);
}
static void unmap(int s) {
    u64 lo, hi;
    range(s, &lo, &hi);
    unmap_range(s, lo, hi);
}

static void release(int s) {
    u64 lo, hi;
    range(s, &lo, &hi);
    struct call *c = enter(s, RELEASE, lo, hi);
    const int rc = rnd(2) ? burrow_decommit(g_proc[s], lo, hi - lo) : burrow_dontneed(g_proc[s], lo, hi - lo);
    if (rc == 0)                               released(c, hi);
    else if (rc != -(int)T_E_IO && c->at > lo) FAIL("an advice was refused (%d) after its first piece", rc);
    leave(rc);
}

// The pages of the space that a commit admits; a range of them, or any range.
static bool g_plain[WIN];
static bool commit_range(int s, u64 *lo, u64 *hi) {
    for (u32 i = 0; i < WIN; i++) g_plain[i] = false;
    for (const struct Vma *v = g_proc[s]->as->vmas; v; v = v->next) {
        if (kind_of(v) != LAZY || !(v->prot & VMA_PROT_WRITE)) continue;
        for (u64 va = v->vaddr_start; va < v->vaddr_end; va += PAGE_SIZE) g_plain[index_(va)] = true;
    }
    range(s, lo, hi);
    if (rnd(4)) {
        const u32 most = 1 + rnd(rnd(4) ? 1400 : 20);
        u32 at = rnd(WIN);
        while (at < WIN && !g_plain[at]) at++;
        u32 to = at;
        while (to < WIN && to < at + most && g_plain[to]) to++;
        if (to > at) { *lo = addr(at); *hi = addr(to); }
    }
    for (u64 va = *lo; va < *hi; va += PAGE_SIZE) if (!g_plain[index_(va)]) return false;
    return true;
}
static u64 g_commits, g_topped_up;
static void commit(int s) {
    struct AddrSpace *as = g_proc[s]->as;
    u64 lo, hi;
    const bool plain = commit_range(s, &lo, &hi);
    const u32 used = g_nused, had = as->page_count;
    const u64 calls = g_calls, ended = g_ended_inside, payments = g_payments, fetched = g_fetched, short_ = g_short;
    struct call *c = enter(s, COMMIT, lo, hi);
    as->page_peak = had;
    const int rc = burrow_commit(g_proc[s], lo, hi - lo);
    const bool alone = g_calls == calls && g_ended_inside == ended;
    const u64 over = g_fetched - fetched - (g_nused - used);
    if (g_paid)            FAIL("a commit (%d) has paid for %llu pages that nobody has", rc, g_paid);
    if (g_short != g_heard) FAIL("the machine had no page for a commit, and nobody is told of it");
    if (rc != -(int)T_E_IO && (rc == -(int)T_E_INVAL) == plain) FAIL("a commit answers %d, and its range is %splain", rc, plain ? "" : "not ");
    if (rc == 0) {
        g_commits++;
        if (alone) is_put_in(c, c->taken ? c->at : lo, hi);
        if (alone && g_payments - payments > 1) FAIL("a commit alone has paid %llu times", g_payments - payments);
        if (alone && over)                      FAIL("a commit alone has paid for %llu pages more than it put in", over);
        g_topped_up += g_payments - payments > 1;
    } else if (alone && rc != -(int)T_E_IO) {
        if (g_nused != used || as->page_count != had) FAIL("a refused commit (%d) has changed something", rc);
    }
    if (alone && as->page_peak != as->page_count && g_short == short_ && rc != -(int)T_E_IO)
        FAIL("a commit (%d) has charged the space for %u pages, and it has %u", rc, as->page_peak, as->page_count);
    leave(rc);
}

// A file's private copy: its pages are there, mapped and paid for, and it has no leaves yet.
static void own_copy(int s, u32 pages) {
    struct Proc *p = g_proc[s];
    const u64 length = (u64)pages * PAGE_SIZE;
    struct Burrow *b = burrow_create_anon_lazy(length);
    if (!addrspace_lock_change(p->as)) {
        if (b) burrow_unref(b);
        return;
    }
    const u64 va = b ? room(s, length) : 0;
    const bool mapped = va && burrow_map(p, b, va, length, VMA_PROT_RW) == 0;
    if (mapped) vma_set_prot_max(vma_lookup(p, va), VMA_PROT_RW);
    spin_unlock(&p->as->lock);
    if (mapped) {
        want(s, va, va + length, LAZY);
        const bool quiet = g_quiet;
        g_quiet = true;
        for (u32 i = g_refuse || rnd(2); i < pages; i++) touch(s, index_(va) + i, true);
        g_quiet = quiet;
        const u32 budget = p->as->page_budget;
        if (g_refuse || rnd(3) == 0) p->as->page_budget = p->as->page_count;   // short of the page that it lacks
        g_refuse = false;
        (void)leaves_out(p->as, va, va + length, true);
        const u64 calls = g_calls, ended = g_ended_inside;
        struct call *c = make(s, COMMIT, va, va + length, b);
        const int rc = burrow_fill_private(p, b, va, length);
        p->as->page_budget = budget;
        if (g_paid) FAIL("a private copy (%d) has paid for %llu pages that nobody has", rc, g_paid);
        if (rc == 0 && g_calls == calls && g_ended_inside == ended) is_put_in(c, va, va + length);
        made(c, rc);
        leave(rc);
    }
    if (b) burrow_unref(b);
}

// Lent memory that the kernel takes out by itself, if it is there still: a close, an undo, the reaper.
static void take_back(int s) {
    struct Proc *p = g_proc[s];
    struct Vma *v = p->as->vmas;
    for (u32 k = rnd(3); v; v = v->next) if (kind_of(v) == SHARED && k-- == 0) break;
    if (!v) return;
    struct Burrow *b = v->burrow;
    const u64 lo = v->vaddr_start, hi = v->vaddr_end;
    burrow_ref(b);
    const u32 by = 1 + rnd(3);
    for (u32 i = index_(lo); by < 3 && addr(i) < hi; i += by) touch(s, i, false);
    struct call *c = enter(s, UNMAP, lo, hi);
    c->lent = true;
    if (burrow_unmap_made(p, b, lo, hi - lo)) { taken(c); g_taken_back++; }
    else if (c->taken)                        FAIL("lent memory was taken, and the answer is that it was not there");
    leave(0);
    burrow_unref(b);
}

static void map_over(int s) {
    struct Proc *p = g_proc[s];
    u64 lo, hi;
    range(s, &lo, &hi);
    struct Burrow *b = burrow_create_anon_lazy(hi - lo);
    if (!b) return;
    struct call *c = enter(s, MAP_OVER, lo, hi);
    struct vma_gone gone = { 0 };
    int rc = burrow_unmap_ahead(p, lo, hi - lo);
    if (rc == 0) {
        rc = burrow_map_fixed(p, b, lo, hi - lo, VMA_PROT_RW, 0, &gone);
        if (rc == 0) vma_set_prot_max(vma_lookup(p, lo), VMA_PROT_RW);
        spin_unlock(&p->as->lock);
        if (rc == 0) {
            c->taken = true;
            want(s, lo, hi, LAZY);
        } else if (gone.leaving) {
            FAIL("a refused map took something");
        }
        burrow_gone_end(p->as, &gone);
    }
    burrow_unref(b);
    leave(rc);
}

static void protect(int s) {
    static const u32 prots[] = { VMA_PROT_RW, VMA_PROT_READ, 0 };
    const u32 prot = prots[rnd(3)];
    u64 lo, hi;
    range(s, &lo, &hi);
    if (rnd(2) && hi - lo > 40 * PAGE_SIZE) hi = lo + (1 + rnd(40)) * PAGE_SIZE;
    (void)enter(s, PROTECT, lo, hi);
    const int rc = burrow_protect(g_proc[s], lo, hi - lo, prot, rnd(40) == 0);
    for (struct Vma *v = g_proc[s]->as->vmas; rc == 0 && v; v = v->next)
        if (v->vaddr_start < hi && v->vaddr_end > lo && v->prot != prot)
            FAIL("a part of the range kept its permission");
    leave(rc);
}

// A sibling's unmap that sleeps between its hold and its end, which no call that runs to
// its own end inside another's pause can do. Every call in progress sees one more unmap.
enum { NOBODY, BEGINS, ASLEEP };
#define DIES 40u
static struct {
    struct vma_gone gone;
    u64 lo, hi;
    int space, state;
    u32 ndies, dies[DIES], born[DIES];      // pages of shared memory that nothing else holds
} g_sleeper[2];
static void unmaps_seen(int s, int by) {
    for (int i = 0; i < g_depth; i++) if (g_call[i].space == s) g_call[i].leaving += (u32)by;
}
static void wake(u32 q) {
    const int s = g_sleeper[q].space, linked = g_sleeper[q].gone.linked;
    struct call *c = enter(s, UNMAP, g_sleeper[q].lo, g_sleeper[q].hi);
    c->leaving -= (u32)linked;
    c->taken    = true;
    g_sleeper[q].state = BEGINS;
    const u64 let_go = g_let_go;
    burrow_gone_end(g_proc[s]->as, &g_sleeper[q].gone);
    g_sleeper[q].gone = (struct vma_gone){ 0 };         // the stack it was on is another call's now
    for (u32 k = 0; k < g_sleeper[q].ndies && g_let_go == let_go; k++) {
        const u32 pg = g_sleeper[q].dies[k];
        if (g_used[pg] && g_born[pg] == g_sleeper[q].born[k]) FAIL("an unmap has returned, and page %u is not free", pg);
    }
    g_sleeper[q].state = NOBODY;
    leave(0);
    unmaps_seen(s, -linked);
}
static bool wanted(const struct call *c) {
    for (u64 va = c->lo; va < c->hi; va += PAGE_SIZE)
        if (g_want[c->space][index_(va)].kind != NOTHING) return true;
    return false;
}
// While another frees what is dead, or at its end.
static void offered(void) {
    const u32 q = rnd(2);
    if (g_quiet || g_alone || g_sleeper[q].state != ASLEEP || rnd(4)) return;
    const bool dying = g_dying;
    const u32 walked = g_walked, depth = (u32)g_depth;
    g_thread++;
    // Between an unmap's hold and its first gap nobody has told the shadow. An unmap of what
    // was empty before may still be helping another, ahead of its hold.
    struct call *c = depth ? &g_call[depth - 1] : NULL;
    if (c && c->what == UNMAP && wanted(c) && !vma_next_overlap_in(g_proc[c->space]->as, c->lo, c->hi)) taken(c);
    wake(q);
    g_ended_inside += depth > 0;
    g_thread--;
    g_dying  = dying;
    g_walked = walked;
}
static u64 common(int s, u32 pages);
static void sleeper(int s) {
    const u32 q = rnd(2), n = 300 + rnd(900);
    if (g_sleeper[q].state == ASLEEP) { wake(q); return; }
    if (g_sleeper[q].state == BEGINS) return;
    u64 va = reserve(s, n, VMA_PROT_RW), length = (u64)n * PAGE_SIZE;
    if (!va) return;
    for (u32 i = 0; i < n; i++) touch(s, index_(va) + i, true);
    // Shared memory behind it, which leaves with it, and dies with its one mapping.
    const u64 also = common(s, DIES);
    for (u32 i = 0; also && i < DIES; i++) touch(s, index_(also) + i, true);
    if (also > va) length = also + DIES * PAGE_SIZE - va;
    g_sleeper[q].state = BEGINS;
    struct call *c = enter(s, UNMAP, va, va + length);
    int rc = burrow_unmap_ahead(g_proc[s], va, length);
    if (rc == 0) {
        g_sleeper[q].ndies = 0;
        const struct Vma *v = also > va ? vma_lookup(g_proc[s], also) : NULL;
        if (v && kind_of(v) == COMMON && v->burrow->mapping_count == 1 && !v->burrow->handle_count &&
            v->vaddr_start >= va && v->vaddr_end <= va + length)      // another call may have mapped more
            for (u64 at = v->vaddr_start; at < v->vaddr_end && g_sleeper[q].ndies < DIES; at += PAGE_SIZE) {
                const struct page *pg = page_at(v, at);
                if (!pg) continue;
                const u32 k = g_sleeper[q].ndies++;
                g_sleeper[q].dies[k] = (u32)(pg - _g_struct_pages);
                g_sleeper[q].born[k] = g_born[pg - _g_struct_pages];
            }
        rc = vma_unmap_in(g_proc[s]->as, false, g_proc[s], va, length, &g_sleeper[q].gone);
        if (rc == 0) taken(c);
        spin_unlock(&g_proc[s]->as->lock);
    }
    leave(rc);
    g_sleeper[q].state = rc ? NOBODY : ASLEEP;
    g_sleeper[q].space = s;
    g_sleeper[q].lo    = va;
    g_sleeper[q].hi    = va + length;
    if (rc == 0) unmaps_seen(s, g_sleeper[q].gone.linked);
}

static void space_end(int s);
static bool busy(int s) {
    for (int i = 0; i < g_depth; i++) if (g_call[i].space == s) return true;
    for (u32 q = 0; q < 2; q++) if (g_sleeper[q].state != NOBODY && g_sleeper[q].space == s) return true;
    return false;
}
// A fork takes a block only when nothing can ever write it: its ceiling goes first.
static void seal_blocks(int s) {
    for (u32 k = 0; k < 40; k++) {
        struct Vma *v = g_proc[s]->as->vmas;
        while (v && !(kind_of(v) == EAGER && (vma_prot_max(v) & VMA_PROT_WRITE))) v = v->next;
        if (!v) return;
        const u64 lo = v->vaddr_start, hi = v->vaddr_end;
        (void)enter(s, PROTECT, lo, hi);
        leave(burrow_protect(g_proc[s], lo, hi - lo, VMA_PROT_READ, true));
        // And often in pieces, for a clone of one pays once for all of them.
        if (hi - lo <= 2 * PAGE_SIZE || rnd(2)) continue;
        (void)enter(s, PROTECT, lo + PAGE_SIZE, lo + 2 * PAGE_SIZE);
        leave(burrow_protect(g_proc[s], lo + PAGE_SIZE, PAGE_SIZE, 0, false));
    }
}
static void fork_(int s, int child) {
    if (rnd(2)) seal_blocks(s);
    if (child == s || busy(child)) return;
    if (g_proc[child]) space_end(child);
    struct call *c = enter(s, FORK, 0, USER_VA_TOP);
    struct AddrSpace *as = addrspace_clone(g_proc[s]->as, false);
    const u32 pauses = c->pauses;               // what is called from here on may use `c`
    leave(as ? 0 : g_dying ? -(int)T_E_IO : -(int)T_E_NOMEM);
    const struct AddrSpace *from = g_proc[s]->as;
    if (from->copying == g_thread) FAIL("a copy has no end");
    if (from->copy_turns && !forks_in(s)) FAIL("a turn outlived its fork");
    for (const struct Vma *v = from->copying ? NULL : from->vmas; v; v = v->next) {
        if (v->burrow && v->burrow->clone_cursor)              FAIL("a cursor outlived its fork");
        if (!as && !g_forked[s] && (v->flags & VMA_FLAG_COW)) FAIL("a failed fork flagged a mapping");
    }
    if (!as) return;
    for (struct vma_gone *g = g_proc[s]->as->leaving; g; g = g->next)
        if (g->leaving) FAIL("something leaves while the space is copied");
    for (u32 i = 0; i < WIN; i++)
        if (g_leaf[s][i].page && g_want[s][i].kind == LAZY) FAIL("a leaf of the parent's outlived the fork");
    if (g_proc[child]) space_end(child);        // a fork inside this one made it
    g_proc[child] = calloc(1, sizeof(struct Proc));
    g_proc[child]->account = &g_account[child % PROGRAMS];
    g_proc[child]->as = as;
    for (u32 i = 0; i < WIN; i++) g_want[child][i] = g_want[s][i];
    g_forked[s] = g_forked[child] = true;
    // Its work: each mapping once in the copy and once in the last walk, and each page and
    // each node of the child's index. A hold may take a few nodes more than its share.
    u64 work = 2ull * as->vma_count + as->page_count;
    for (struct Vma *v = as->vmas; v; v = v->next) {
        const struct Vma *u = as->vmas;         // the first piece of a block, which another may part
        while (u != v && u->burrow != v->burrow) u = u->next;
        if (kind_of(v) != EAGER || u != v) continue;
        block(v->burrow, child, true);
        work -= burrow_backing_pages(v->burrow->size);
        g_blocks_forked++;
    }
    look(child, "in the child");             // what it pays for is part of the work
    if (pauses > work / SCHED_LOOP_STRIDE || pauses + 1u < work / (SCHED_LOOP_STRIDE + 8u))
        FAIL("a fork of %llu steps paused %u times", work, pauses);
    g_forks++;
}

// A handle on an eager block, as a Loom's registered buffer is: it may outlive the mapping.
// As there, the mapping must be writable, and no fork takes the block from then on.
static void unpin(u32 q) {
    struct Burrow *b = g_pin[q].burrow;
    struct Proc *p = g_proc[g_pin[q].space];
    u32 refund = 0;
    g_pin[q].burrow = NULL;
    (void)burrow_unref_settled(b, p, &refund);
    if (refund) addrspace_uncharge_pages(p->as, refund);
}
static void pin(int s) {
    const u32 q = rnd(PINS);
    if (g_pin[q].burrow) { unpin(q); return; }
    if (!addrspace_lock_change(g_proc[s]->as)) return;
    for (struct Vma *v = g_proc[s]->as->vmas; v; v = v->next) {
        if (kind_of(v) != EAGER || !(v->prot & VMA_PROT_WRITE) || rnd(2)) continue;
        burrow_note_written_past(v->burrow);
        burrow_ref(v->burrow);
        g_pin[q].burrow = v->burrow;
        g_pin[q].space  = s;
        break;
    }
    spin_unlock(&g_proc[s]->as->lock);
}

// An exiting thread, from the last point where it may sleep to its last store.
static void hold_copies(int s) {
    if (g_held || g_proc[s]->as->copying) return;
    addrspace_hold_copies(g_held = g_proc[s]->as);
}

// The claim is taken before the mapping, and the server may let its memory go at any time.
static void server(bool again) {
    if (g_server) burrow_unref(g_server);
    g_server = again ? burrow_create_anon((1 + rnd(rnd(2) ? 700 : 12)) * PAGE_SIZE, true) : NULL;
}
static void share_in(int s) {
    struct Proc *p = g_proc[s];
    if (!g_server || rnd(12) == 0) server(true);
    if (!g_server) return;
    const u64 length = burrow_get_size(g_server);
    struct retain_hold *hold;
    if (!retain_hold_new(burrow_retainee(g_server), p->account, &hold)) return;
    if (!addrspace_lock_change(p->as)) {
        retain_hold_put(hold);
        return;
    }
    const u64 va = room(s, length);
    const bool mapped = va && burrow_share_into(p, g_server, va, VMA_PROT_RW) == 0;
    if (mapped) {
        vma_retain_in(p->as, va, g_server, hold);
        hold = NULL;
        g_claims++;
    }
    spin_unlock(&p->as->lock);
    retain_hold_put(hold);
    if (mapped) want(s, va, va + length, SHARED);
}

// A device's buffer, which the program that made it maps, often more than once, and may
// close before. An unmap cuts such a mapping, and the pieces share its claim.
static struct KObj_DMA *g_buffer[4];
void kobj_dma_ref(struct KObj_DMA *k) { k->ref++; }
u64 kobj_dma_pa_at(const struct KObj_DMA *k, u64 off) { (void)k; (void)off; FAIL("no window here is filled"); }
void kobj_dma_unref(struct KObj_DMA *k) {
    if (--k->ref) return;
    retain_object_gone(&k->retain);
    g_structs--;
    free(k);
}
struct retainee kobj_dma_retainee(struct KObj_DMA *k) {
    return (struct retainee){ &k->retain, 1ull << k->blk[0].order };
}
static void buffer(u32 q, bool again) {
    if (g_buffer[q]) kobj_dma_unref(g_buffer[q]);
    g_buffer[q] = again ? calloc(1, sizeof(*g_buffer[q])) : NULL;
    if (!again) return;
    g_structs++;
    g_buffer[q]->magic = KOBJ_DMA_MAGIC;
    g_buffer[q]->ref   = 1;
    g_buffer[q]->blk[0].order = 1 + rnd(4);
    g_buffer[q]->size  = ((size_t)PAGE_SIZE << g_buffer[q]->blk[0].order) - rnd(2) * PAGE_SIZE;
}
static void window(int s) {
    struct Proc *p = g_proc[s];
    const u32 q = rnd(4);
    if (!g_buffer[q] || rnd(4) == 0) buffer(q, true);
    struct KObj_DMA *k = g_buffer[q];
    const u64 length = k->size;
    struct retain_hold *hold;
    if (!retain_hold_new(kobj_dma_retainee(k), p->account, &hold)) return;
    struct Burrow *b = burrow_create_dma(k);
    if (!addrspace_lock_change(p->as)) {
        if (b) burrow_unref(b);
        retain_hold_put(hold);
        return;
    }
    const u64 va = b ? room(s, length) : 0;
    const bool mapped = va && burrow_map(p, b, va, length, VMA_PROT_RW) == 0;
    if (mapped) {
        vma_retain_in(p->as, va, b, hold);
        hold = NULL;
        g_windows++;
    }
    if (b) burrow_unref(b);
    spin_unlock(&p->as->lock);
    retain_hold_put(hold);
    if (mapped) want(s, va, va + length, WINDOW);
    if (rnd(3) == 0) buffer(q, false);
    // Often in two pieces at once, and then without the first.
    if (!mapped || length <= 2 * PAGE_SIZE || rnd(2)) return;
    unmap_range(s, va + PAGE_SIZE, va + 2 * PAGE_SIZE);
    look(s, "after a cut");
    if (rnd(2)) unmap_range(s, va, va + PAGE_SIZE);
}

static u64 common(int s, u32 pages) {
    struct Proc *p = g_proc[s];
    const u64 length = (u64)pages * PAGE_SIZE;
    struct Burrow *b = burrow_create_anon_shared(length, p->as, false);
    if (!addrspace_lock_change(p->as)) {
        if (b) burrow_unref(b);
        return 0;
    }
    const u64 va = b ? room(s, length) : 0;
    const bool mapped = va && burrow_map(p, b, va, length, VMA_PROT_RW) == 0;
    spin_unlock(&p->as->lock);
    if (b) burrow_unref(b);
    if (mapped) want(s, va, va + length, COMMON);
    return mapped ? va : 0;
}

// A sharer outlives the payer: it has touched some of the memory and cut its view of it,
// and the next page it makes hands the record over to it.
static void heir(void) {
    if (!g_proc[1] || busy(1) || busy(2)) return;
    const u32 n = 2 + rnd(500);
    const u64 va = common(1, n);
    for (u32 i = 0; va && i < n; i += 1 + rnd(3)) touch(1, index_(va) + i, true);
    fork_(1, 2);
    if (!va || !g_proc[2]) return;
    for (u32 i = 0; i < n; i += 1 + rnd(3)) touch(2, index_(va) + i, false);
    for (u32 k = rnd(20); k > 0; k--) (void)burrow_protect(g_proc[2], va + rnd(n) * PAGE_SIZE, PAGE_SIZE, VMA_PROT_READ, false);
    space_end(1);
    for (u32 i = 0; i < n; i++) touch(2, index_(va) + i, true);
}
static void guard(int s, u32 pages) {
    struct Proc *p = g_proc[s];
    const u64 length = (u64)pages * PAGE_SIZE;
    if (!addrspace_lock_change(p->as)) return;
    const u64 va = room(s, length);
    struct Vma *v = va ? vma_alloc_guard(va, va + length) : NULL;
    const bool mapped = v && vma_insert_in(p->as, false, v) == 0;
    if (v && !mapped) vma_free(v);
    spin_unlock(&p->as->lock);
    if (mapped) want(s, va, va + length, GUARD);
}

// Many mappings of a page, with nothing in half of them: a piece counts mappings too.
static void many(int s) {
    for (u32 k = 100 + rnd(300); k > 0; k--) {
        const u64 va = reserve(s, 1, k % 2 ? VMA_PROT_READ : VMA_PROT_RW);
        if (va && k % 4 == 0) touch(s, index_(va), true);
    }
}

// With no sibling at its pauses: what they map there could leave no room for many.
static void empty(int s) {
    const bool quiet = g_quiet;
    g_quiet = true;
    unmap_range(s, WIN_LO, addr(WIN));
    g_quiet = quiet;
    look(s, "with nothing mapped");         // and forgets the blocks that went
}

// A fork of so many that each of its two walks over them has to pause, whatever the seed.
static void fork_many(void) {
    int s = 0, child = 0;
    while (s < SPACES && !g_proc[s]) s++;
    while (child < SPACES && (child == s || busy(child))) child++;
    if (s == SPACES || child == SPACES) return;         // a sleeping thread has the other two
    g_proc[s]->as->vma_count -= g_count_bias[s];        // room for all of them
    g_count_bias[s] = 0;
    empty(s);
    while (g_proc[s]->as->vma_count < 600) many(s);
    const u64 forks = g_forks;
    fork_(s, child);
    if (g_forks != forks + 1)
        FAIL("a fork of %u mappings is refused: %u pages of %u", g_proc[s]->as->vma_count, g_proc[s]->as->page_count, g_proc[s]->as->page_budget);
}

// An unmap of so many that all but the first of them leave as one run, with a device window
// behind them, which must not: whatever the seed.
static void unmap_many_and_a_window(void) {
    int s = 0;
    while (s < SPACES && !g_proc[s]) s++;
    if (s == SPACES) return;
    g_proc[s]->as->vma_count -= g_count_bias[s];
    g_count_bias[s] = 0;
    empty(s);
    while (g_proc[s]->as->vma_count < 400) many(s);
    const u64 windows = g_windows;
    for (u32 k = 0; k < 50 && g_windows == windows; k++) {
        unmap_range(s, addr(WIN - 16u), addr(WIN));     // room for the longest there is
        window(s);
    }
    if (g_windows == windows) FAIL("no device window behind many mappings");
    unmap_range(s, WIN_LO, addr(WIN));
    look(s, "with many mappings and a window unmapped");
}

static void any_call(void) {
    int s = g_depth && rnd(4) ? g_call[g_depth - 1].space : (int)rnd(SPACES);
    if (!g_proc[s]) s = 0;
    g_calls++;
    switch (rnd(26)) {
    case 0: case 1: case 2:
        (void)reserve(s, rnd(3) ? 1 + rnd(rnd(2) ? 900 : 30) : 256, rnd(5) ? VMA_PROT_RW : VMA_PROT_READ);
        break;
    case 3: attach(s, 1 + rnd(rnd(2) ? 700 : 9)); break;
    case 4: case 5: case 6: case 7: {
        const bool write = rnd(4) != 0;
        const u32 by = rnd(4) ? 1 : 1 + rnd(9);
        u32 n = 1 + rnd(rnd(3) ? 900 : 40);
        for (u32 i = rnd(WIN); i < WIN && n > 0; i += by, n--) touch(s, i, write);
        break;
    }
    case 8: case 9: unmap(s); break;
    case 10: release(s); break;
    case 11: map_over(s); break;
    case 12: protect(s); break;
    case 13: pin(s); break;
    case 14:
        if (rnd(2))           share_in(s);
        else if (rnd(2) == 0) window(s);
        break;
    case 15: if (g_depth || rnd(3) == 0) fork_(s, 1 + (int)rnd(SPACES - 1)); break;
    case 16: if (rnd(4) == 0) many(s); break;
    case 17: (void)common(s, 1 + rnd(rnd(2) ? 600 : 12)); break;
    case 19: if (rnd(3) == 0) heir(); break;
    case 18: if (rnd(3) == 0) guard(s, 1 + rnd(6)); break;
    case 20: sleeper(s); break;
    case 21: case 22: commit(s); break;
    case 23: hold_copies(s); break;
    case 24: own_copy(s, 1 + rnd(rnd(3) ? 900 : 9)); break;
    case 25: take_back(s); break;
    }
    for (int k = 0; k < SPACES; k++) if (g_proc[k]) look(k, "after a call");
}

// A sibling that knows where the call beneath works: it cuts what is there, takes it, or puts its own in.
static void meddle(void) {
    const int s = g_call[g_depth - 1].space;
    g_calls++;
    g_aims = true;
    switch (rnd(5)) {
    case 0: case 1: protect(s); break;
    case 2: unmap(s); break;
    case 3: map_over(s); break;
    case 4: sleeper(s); break;
    }
    g_aims = false;
    look(s, "after a sibling that knows where");
}

// A sibling's private copy that is refused, and undoes itself, while the unmap beneath gives back.
static void refused_beside(void) {
    const int s = g_call[g_depth - 1].space;
    g_calls++;
    g_refuse = true;
    own_copy(s, 200 + rnd(400));
    g_refuse = false;
    look(s, "after a copy that was refused beside an unmap");
}

static void space_begin(void) {
    g_proc[0] = calloc(1, sizeof(struct Proc));
    g_proc[0]->account = &g_account[0];
    g_proc[0]->as = addrspace_alloc(rnd(3) ? 20000 : 1500 + rnd(3000));
    if (!g_proc[0]->as) FAIL("no first space");
    if (rnd(3) == 0) g_proc[0]->as->vma_count = g_count_bias[0] = (u32)PROC_VMA_MAX - 4u - rnd(8);
}
static void space_end(int s) {
    const bool quiet = g_quiet;
    g_quiet = true;
    for (u32 q = 0; q < 2; q++) if (g_sleeper[q].state == ASLEEP && g_sleeper[q].space == s) wake(q);
    for (u32 q = 0; q < PINS; q++) if (g_pin[q].burrow && g_pin[q].space == s) unpin(q);
    if (g_held == g_proc[s]->as) holder_lets_go();
    g_forked[s] = false;
    g_proc[s]->as->vma_count -= g_count_bias[s];
    g_count_bias[s] = 0;
    for (u32 i = 0; i < WIN; i++) {
        leaf_out(s, i);
        g_want[s][i] = (struct want){ NOTHING, 0 };
    }
    for (u32 k = 0; k < g_nblocks; k++) if (g_block[k].space == s) g_block[k].burrow = NULL;
    addrspace_unref(g_proc[s]->as);
    free(g_proc[s]);
    g_proc[s] = NULL;
    g_quiet = quiet;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    g_rng = strtoul(argv[1], NULL, 10) * 0x9E3779B97F4A7C15ull + 1;
    const u32 rounds = (u32)strtoul(argv[2], NULL, 10);
    g_alone = argc > 3;
    if (posix_memalign((void **)&g_arena, PAGE_SIZE, (u64)PAGES * PAGE_SIZE) != 0) return 2;
    _g_struct_pages  = calloc(PAGES, sizeof(struct page));
    _g_zone_base_pfn = kva_to_pa(g_arena) / PAGE_SIZE;
    burrow_init();
    vma_init();
    retain_init();
    burrow_piece_pause_hook_for_test(paused);
    addrspace_copy_hook_for_test(copied);
    const u32 pages = g_nused;
    const u64 structs = g_structs;
    for (u32 r = 0; r < rounds; r++) {
        space_begin();
        g_fail_structs = rnd(2) ? 40 : 0;
        g_fail_pages   = g_fail_structs * 10;
        g_may_die      = rnd(4) == 0;
        g_no_room      = rnd(2) ? 8 : 0;
        for (u32 k = 0; k < STEPS; k++) {
            g_op++;
            any_call();
        }
        g_fail_structs = g_fail_pages = g_no_room = 0;
        g_may_die = false;
        if (r + 1 == rounds) { if (g_alone) fork_many(); else unmap_many_and_a_window(); }
        if (rnd(2)) server(false);          // a mapping of a program's is then the last
        for (int s = SPACES - 1; s >= 0; s--) if (g_proc[s]) space_end(s);
        server(false);
        for (u32 q = 0; q < 4; q++) buffer(q, false);
        for (int a = 0; a <= PROGRAMS; a++)
            if (g_account[a].used[CLASS_RETAIN] || g_account[a].refs != 1)
                FAIL("account %d is left with %llu pages and %u references", a, g_account[a].used[CLASS_RETAIN], g_account[a].refs);
        if (g_nused != pages)     FAIL("%u pages are left", g_nused - pages);
        if (g_structs != structs) FAIL("%u structs are left", (u32)(g_structs - structs));
    }
    static const char *const names[COSTS] = { "leaves", "pages", "structs", "mappings passed", "pages to put in" };
    for (int i = 0; g_alone && i < COSTS; i++)
        if (g_longest[i] > HOLD_MAX) FAIL("one hold of the lock took %u %s", g_longest[i], names[i]);
    char inside[200];
    snprintf(inside, sizeof(inside), ", %llu commits topped up, %llu ended inside another, %llu of them beside a helper, "
             "%llu stores in a copy, %llu waits for a copy", g_topped_up, g_ended_inside, g_let_go, g_stores, g_copy_waits);
    if (!g_alone && rounds >= 40 && g_let_go == 0) FAIL("no unmap ended while another call freed a piece of it");
    printf("ok: %llu calls, %llu pauses, %llu gaps, %llu joins, %llu commits, %llu filled, %llu made and refused, %llu taken back, %llu forks, %llu blocks forked, %llu refused, "
           "%llu died, %llu lent, %llu windows, %llu claims refused, %llu pauses of a copy, %llu copies held off, %llu rests%s; "
           "longest hold %u leaves, %u pages, %u structs\n", g_calls, g_pauses, g_gaps, g_joins, g_commits, g_filled, g_unmade, g_taken_back, g_forks, g_blocks_forked,
           g_refused, g_died, g_claims, g_windows, g_claims_refused, g_copy_pauses, g_holds_waited, g_rests, g_alone ? "" : inside,
           g_longest[LEAVES], g_longest[FREED], g_longest[STRUCTS]);
    return 0;
}
