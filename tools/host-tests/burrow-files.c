// Mapped files, and the 9P sessions they are of. kernel/image.c, burrow.c, vma.c,
// pagemap.c and addrspace.c are the tree's own, compiled for the host by
// tools/test-burrow-files.py; burrow-machine.h and this file are the rest of the kernel.
//
// The image cache keeps a file open that nobody has open any more, but not once nobody can
// open anything of its session either (ARCH 21.12 part 7). Whoever drops the last mapping
// then has to ask the cache, and may only be another call that finishes an unmap: so the
// Burrow comes back alive, with a handle reference, on the stack of the dead ones. Random
// calls run here, and in every gap of an unmap or a fork, and between a drop of a reference
// and what follows from it, more of them, up to five deep.
// What is asked:
//
//   - a file is closed once, with no lock held, and when nothing refers to it;
//   - with no call in progress, a file of a session that nobody holds, and one that lost a
//     name while it was open, is open only while a mapping or a pin is on it;
//   - an image that nobody uses stays in the cache until a map needs its place, its session
//     ends or its own file loses a name. A file's number may be another file's after that;
//   - a mapped image is an entry of the cache, or has somebody who pays for its pages;
//   - at the end every file is closed, no image is cached, and no struct or page is left.
//
// The pages of the images that nobody uses, and the nodes over them, are the ones counted as spare
// (capacity_spare_moved), all of them and no other's, whoever comes, goes, reads a page or has the
// cache give some back. They go in steps (capacity_step_begin), and wherever the CPU is offered
// whoever asks for them has some.
//
// One thread and no page tables. A page is read into an image in the cache alone, whose pages no
// space pays for. Usage: SEED CALLS

#include "burrow-machine.h"
#include <thylacine/dev.h>
#include <thylacine/image.h>

#define SPACES    3
#define SESSIONS  64
#define PATHS     24                    // the files a session has
#define PINS      8
#define LARGE     700                   // pages of one file of each session, more than a step gives
#define DEPTH     5                     // calls inside calls
#define BUDGET    PAGES
#define WIN_LO    0x100000000ull
#define WIN_HI    (WIN_LO + (1ull << 32))
#define DC        '9'

// ---- Sessions and their files ---------------------------------------------------------

// held: the root, and each open file but those that only the cache or a mapping keeps.
static struct { bool root; int held, open; u64 devno; } g_session[SESSIONS];
struct file { struct Spoor c; int session; bool handed, closed, unnamed, cached; struct file *next; };
static struct file *g_files;
static u32 g_version[SESSIONS][PATHS];  // of the file that has the number now
static u64 g_devno;

enum by { MAP, UNMAP, FORK, EXIT, SESSION, PIN, NAME, KINDS };
static struct { enum by by; int space; } g_call[DEPTH + 1];
static int g_depth;
static u64 g_calls, g_copies, g_gaps, g_died, g_refused, g_closed[KINDS], g_sessions;

static struct file *file_of(const struct Spoor *c) { return (struct file *)c; }

static void unhold(int s) {
    if (g_session[s].held <= 0) FAIL("a session is let go of twice");
    if (--g_session[s].held == 0) (void)image_cache_reclaim_dev(DC, g_session[s].devno);
}
static void close_(struct file *f) {
    if (g_locks)    FAIL("a file is closed under a lock");
    if (f->closed)  FAIL("a file is closed twice");
    if (f->c.ref)   FAIL("a file is closed under a reference");
    if (f->cached && !f->unnamed && g_session[f->session].held > 0 && g_call[g_depth].by != MAP)
        FAIL("an image leaves the cache for another file's sake");
    f->closed = true;
    g_session[f->session].open--;
    g_closed[g_call[g_depth].by]++;
    if (!f->handed) unhold(f->session);
}
static struct Spoor *alive(struct Spoor *c, int refs) {
    if (c->magic != SPOOR_MAGIC || file_of(c)->closed || refs <= 0) FAIL("a closed file is used");
    return c;
}

// kernel/spoor.c: all references together are one of the keeps.
void spoor_ref(struct Spoor *c) { alive(c, c->ref)->ref++; }
void spoor_clunk(struct Spoor *c) {
    if (!c || --alive(c, c->ref)->ref > 0) return;
    if (c->kept > 1) {
        file_of(c)->handed = true;
        unhold(file_of(c)->session);
    }
    if (--c->kept == 0) close_(file_of(c));
}
void spoor_keep(struct Spoor *c) {
    alive(c, c->ref)->kept++;
    file_of(c)->cached = true;
    spoor_clunk(c);
}
void spoor_unkeep(struct Spoor *c) {
    if (c && --alive(c, c->kept)->kept == 0) close_(file_of(c));
}
bool spoor_keep_is_last(const struct Spoor *c) { return c->ref == 0 && c->kept == 1; }

static bool versioned(struct Spoor *c) { return c->qid.path % 5 != 0; }
static bool unheld(struct Spoor *c)    { return g_session[file_of(c)->session].held == 0; }
static struct Dev g_dev = { .dc = DC, .name = "files", .content_versioned = versioned, .unheld = unheld };

static struct Spoor *file_open(int s, u32 path) {
    struct file *f = calloc(1, sizeof(*f));
    f->c = (struct Spoor){ .magic = SPOOR_MAGIC, .dev = &g_dev, .dc = DC, .ref = 1, .kept = 1,
                           .devno = g_session[s].devno, .qid = { .path = path, .vers = g_version[s][path] } };
    f->session = s;
    f->next = g_files;
    g_files = f;
    g_session[s].held++;
    g_session[s].open++;
    return &f->c;
}

// ---- No leaves ------------------------------------------------------------------------

long mmu_uninstall_user_range(struct AddrSpace *as, u64 lo, u64 hi) { (void)as; (void)lo; (void)hi; return 0; }
u64  mmu_leaves_end(struct AddrSpace *as, u64 lo, u64 hi, struct leaf_budget *left) { (void)as; (void)lo; (void)left; return hi; }
long mmu_clear_user_range(struct AddrSpace *as, u64 lo, u64 hi, struct user_clear *c) { (void)c; return mmu_uninstall_user_range(as, lo, hi); }
void mmu_clear_end(struct user_clear *c) { (void)c; }
u64  mmu_reclaim_tables(struct AddrSpace *as, u64 lo, u64 hi, u32 steps) { FAIL("no table was kept"); }
static u32 (*g_pool_asks)(u32);
static long long g_spare;
static u64 g_read, g_given, g_asked, g_steps;
static bool g_step;
void capacity_step_begin(void) {
    if (g_step)  FAIL("a step within a step");
    if (g_locks) FAIL("a step begins under a lock");
    g_step = true;
    g_steps++;
}
void capacity_step_end(void) {
    if (!g_step) FAIL("no step ends");
    if (g_locks) FAIL("a step ends under a lock");
    g_step = false;
}
static u32 pool_asks(u32 n) {
    capacity_step_begin();
    const u32 got = g_pool_asks(n);
    capacity_step_end();
    return got;
}
void capacity_set_reclaim(u32 (*fn)(u32)) { g_pool_asks = fn; }
void capacity_spare_moved(u32 was, u32 now) {
    g_spare += (long long)now - was;
    if (g_spare < 0) FAIL("less than nothing is spare");
}
void capacity_spare_taken(void) {
    if (!g_step) FAIL("a spare page is taken off outside a step");
}
static void spare_page_goes(void) {
    if (!g_step) FAIL("a spare page is freed outside a step");
    capacity_spare_moved(1, 0);
}

// ---- The calls ------------------------------------------------------------------------

static struct Proc   *g_proc[SPACES];
static struct Burrow *g_pin[PINS];      // a fault holds the image over its read
void image_cache_init(void);

static bool busy(int space) {
    for (int d = 1; d <= g_depth; d++) if (g_call[d].space == space) return true;
    return false;
}
static struct AddrSpace *enter(enum by by, int space) {
    g_depth++;
    g_call[g_depth].by = by;
    g_call[g_depth].space = space;
    return space < 0 ? NULL : g_proc[space]->as;
}
static void leave(void) {
    g_depth--;
    g_dying = false;
}
static void any_call(void);
static void fork_(int space);
static void some_calls(void) { if (g_depth < DEPTH) siblings(4, any_call); }
static int g_fork_in;
static void a_fork(void) { fork_(g_fork_in); }
static void paused(struct AddrSpace *as, u64 at) {
    (void)as; (void)at;
    if (g_locks) FAIL("a pause under a lock");
    g_gaps++;
    if (g_depth < DEPTH && rnd(2)) {
        g_fork_in = g_call[g_depth].space;
        siblings(2, a_fork);                // it finishes this unmap
    }
    some_calls();
}
static void copied(struct AddrSpace *as) {
    (void)as;
    if (g_locks) FAIL("a copy pauses under a lock");
    g_copies++;
    some_calls();
}

// Another CPU's turn after a drop: of the many that a call makes, a few.
static u64 g_after_drops;
static u32 g_turns;
static void dropped(const struct Burrow *v, enum burrow_hold at) {
    if (at != BURROW_AFTER_DROP || g_locks || g_depth >= DEPTH) return;
    if (v->type == BURROW_TYPE_FILE && v->unnamed && rnd(2)) {
        g_after_drops++;                    // another image's last drop, which takes this one too
        for (int s = 0; s < SESSIONS; s++) image_cache_reclaim_unnamed(DC, g_session[s].devno);
        return;
    }
    if (g_turns >= 3 || rnd(20)) return;
    g_turns++;
    g_after_drops++;
    siblings(3, any_call);
}

static void spare_adds_up(void) {
    const u32 idle = image_cache_idle_pages_for_test();
    if (g_spare != idle) FAIL("%lld pages are counted as spare, and %u are", g_spare, idle);
}

static bool map(int space, struct Burrow *b, u64 length, u32 prot) {
    struct AddrSpace *as = g_proc[space]->as;
    u64 va = 0;
    if (!addrspace_lock_change(as)) return false;
    const bool ok = vma_find_gap(g_proc[space], length, WIN_LO, WIN_HI, &va) == 0 &&
                    burrow_map(g_proc[space], b, va, length, prot) == 0;
    spin_unlock(&as->lock);
    if (!ok) g_refused++;
    return ok;
}

// SYS_MMAP of a file: the descriptor may be closed before the mapping, after it, or late.
static void map_file(int space) {
    int s = (int)rnd(SESSIONS), tries = SESSIONS;
    while (tries && !(g_session[s].held > 0 && g_session[s].open > 0) && !g_session[s].root) {
        s = (s + 1) % SESSIONS;
        tries--;
    }
    if (!tries) return;
    const u32 path = rnd(PATHS);
    const u64 length = (path == PATHS - 1 ? LARGE : 1 + path % 3) * PAGE_SIZE;
    struct AddrSpace *as = enter(MAP, space);
    struct Spoor *fd = file_open(s, path);
    spoor_ref(fd);                      // the image takes this one
    struct Burrow *b = image_lookup_or_create(fd, 0, length, false, 1u << 20, as, false);
    if (!b) spoor_clunk(fd);
    spare_adds_up();                    // held and not mapped yet
    if (rnd(3)) {
        spoor_clunk(fd);
        fd = NULL;
    }
    if (rnd(4) == 0) some_calls();      // others end the session, or ask the cache
    if (b && rnd(12)) (void)map(space, b, length, VMA_PROT_READ);
    burrow_unref(b);
    spoor_clunk(fd);
    leave();
}

// More mappings than an unmap takes in a piece, files among them.
static void fill_space(int space) {
    for (u32 k = 100 + rnd(300); k > 0; k--) {
        struct Burrow *b = burrow_create_anon_lazy(PAGE_SIZE);
        if (b) (void)map(space, b, PAGE_SIZE, k & 1 ? VMA_PROT_RW : VMA_PROT_READ);
        burrow_unref(b);
        if (k % 8 == 0) map_file(space);
    }
}

static void unmap(int space) {
    const u64 lo = WIN_LO + (u64)rnd(rnd(2) ? 20 : 300) * PAGE_SIZE;
    const u64 n  = 1 + rnd(rnd(4) ? 1500 : 20);
    (void)enter(UNMAP, space);
    if (burrow_detach_range(g_proc[space], lo, n * PAGE_SIZE) != 0) g_died += g_dying;
    leave();
}

static void fork_(int space) {
    const int child = (int)rnd(SPACES);
    if (child == space || busy(child)) return;
    struct AddrSpace *copy = addrspace_clone(enter(FORK, space), false);
    leave();
    if (!copy) return;
    (void)enter(EXIT, child);
    struct AddrSpace *old = g_proc[child]->as;
    g_proc[child]->as = copy;           // nobody runs in it, or may from here on see it
    addrspace_unref(old);
    leave();
}

static void exit_(int space) {
    if (busy(space)) return;
    struct AddrSpace *old = enter(EXIT, space);
    g_proc[space]->as = addrspace_alloc(BUDGET);
    if (!g_proc[space]->as) {
        g_proc[space]->as = old;
        g_refused++;
    } else {
        addrspace_unref(old);
    }
    leave();
}

static void session_begin(void) {
    for (int s = 0; s < SESSIONS; s++) {
        if (g_session[s].held || g_session[s].open) continue;
        g_session[s].root  = true;
        g_session[s].held  = 1;
        g_session[s].devno = ++g_devno;
        g_sessions++;
        return;
    }
}
static void session_end(int s) {
    if (!g_session[s].root) return;
    (void)enter(SESSION, -1);
    g_session[s].root = false;
    unhold(s);
    leave();
}

// The server took a name of the file away. The file may have another, by which it is mapped again,
// or be gone, and its number the next file's.
static void name_gone(void) {
    const int s = (int)rnd(SESSIONS);
    const u32 path = rnd(PATHS);
    if (!g_session[s].open) return;
    (void)enter(NAME, -1);
    for (struct file *f = g_files; f; f = f->next)
        if (!f->closed && f->session == s && f->c.qid.path == path) f->unnamed = true;
    if (rnd(2)) g_version[s][path]++;
    image_cache_name_gone(DC, g_session[s].devno, path);
    leave();
}

static void pin(int space) {
    const u32 q = rnd(PINS);
    (void)enter(PIN, -1);
    struct Burrow *b = g_pin[q];
    g_pin[q] = NULL;
    burrow_unref(b);
    for (struct Vma *v = b ? NULL : g_proc[space]->as->vmas; v; v = v->next) {
        if (!v->burrow || v->burrow->type != BURROW_TYPE_FILE || rnd(9)) continue;
        burrow_ref(v->burrow);
        g_pin[q] = v->burrow;
        const size_t count = v->burrow->page_count, at = rnd((u32)count);
        const size_t many = count == LARGE && g_nused < PAGES / 2 ? LARGE : 1;
        for (size_t k = 0; k < many && v->burrow->cached; k++) {
            if (burrow_file_slot_for_test(v->burrow, (at + k) % count)) continue;
            burrow_file_install_page_for_test(v->burrow, (at + k) % count);
            g_read++;
        }
        break;
    }
    leave();
}

static void any_call(void) {
    const int space = (int)rnd(SPACES);
    g_calls++;
    switch (rnd(27)) {
    case 0: case 1:                 session_begin(); break;
    case 2:                         session_end((int)rnd(SESSIONS)); break;
    case 3: case 4: case 5: case 6: map_file(space); break;
    case 7: case 8:                 fill_space(space); break;
    case 9: case 10: case 11:       pin(space); break;
    case 12: case 13:               fork_(space); break;
    case 14:                        if (rnd(4) == 0) exit_(space); break;
    case 22: case 23: case 24: case 25: name_gone(); break;
    case 26:                        g_given += pool_asks(1 + rnd(6)); break;
    default:                        unmap(space); break;
    }
}

// ---- What is asked --------------------------------------------------------------------

static bool on_a_space(const struct Spoor *c) {
    for (int p = 0; p < SPACES; p++)
        for (const struct Vma *v = g_proc[p]->as->vmas; v; v = v->next)
            if (v->burrow && v->burrow->type == BURROW_TYPE_FILE && v->burrow->spoor == c) return true;
    for (u32 q = 0; q < PINS; q++)
        if (g_pin[q] && g_pin[q]->spoor == c) return true;
    return false;
}

// Between two calls. Forgets the files that are closed.
static void look(void) {
    spare_adds_up();
    for (int p = 0; p < SPACES; p++)
        for (const struct Vma *v = g_proc[p]->as->vmas; v; v = v->next)
            if (v->burrow && v->burrow->type == BURROW_TYPE_FILE && !v->burrow->cached && !v->burrow->payer_record)
                FAIL("the pages of a mapped image are nobody's");
    for (struct file **at = &g_files; *at; ) {
        struct file *f = *at;
        if (f->closed) {
            *at = f->next;
            free(f);
            continue;
        }
        if (g_session[f->session].held == 0 && !on_a_space(&f->c))
            FAIL("a file of a session that nobody holds stays open: %d references, %d keeps", f->c.ref, f->c.kept);
        if (f->unnamed && !on_a_space(&f->c))
            FAIL("a file that lost its name stays open: %d references, %d keeps", f->c.ref, f->c.kept);
        at = &f->next;
    }
}
// Wherever the CPU is offered: another may ask the pool there.
static void look_at_records(void) {
    if (g_step) FAIL("the CPU is offered in a step");
    spare_adds_up();
    if (g_spare == 0 || rnd(4)) return;
    if (pool_asks(1) == 0) FAIL("%lld pages count as spare, and who asks has none", g_spare);
    g_asked++;
}
static bool unmap_waits(const struct Rendez *r) {
    for (int s = 0; s < SPACES; s++) if (g_proc[s] && unmap_of(g_proc[s]->as, r)) return true;
    return false;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    g_rng = strtoul(argv[1], NULL, 10) * 0x9E3779B97F4A7C15ull + 1;
    const u32 calls = (u32)strtoul(argv[2], NULL, 10);
    if (posix_memalign((void **)&g_arena, PAGE_SIZE, (u64)PAGES * PAGE_SIZE) != 0) return 2;
    _g_struct_pages  = calloc(PAGES, sizeof(struct page));
    _g_zone_base_pfn = kva_to_pa(g_arena) / PAGE_SIZE;
    burrow_init();
    vma_init();
    retain_init();
    image_cache_init();
    burrow_piece_pause_hook_for_test(paused);
    addrspace_copy_hook_for_test(copied);
    burrow_hold_hook_for_test(NULL, dropped);
    const u64 structs = g_structs;
    const u32 pages = g_nused;
    for (int p = 0; p < SPACES; p++) {
        g_proc[p] = calloc(1, sizeof(struct Proc));
        g_proc[p]->as = addrspace_alloc(BUDGET);
    }
    for (g_op = 0; g_op < calls; g_op++) {
        g_fail_structs = g_op % 256 < 128 ? 0 : 60;
        g_may_die      = g_op % 512 < 128;
        g_turns        = 0;
        any_call();
        look();
    }
    g_fail_structs = 0;
    g_may_die = false;
    burrow_hold_hook_for_test(NULL, NULL);      // nobody else maps from here on
    for (u32 q = 0; q < PINS; q++) {
        burrow_unref(g_pin[q]);
        g_pin[q] = NULL;
    }
    for (int p = 0; p < SPACES; p++) exit_(p);
    look();
    for (int s = 0; s < SESSIONS; s++) session_end(s);
    for (const struct file *f = g_files; f; f = f->next) if (!f->closed) FAIL("a file stays open");
    for (int p = 0; p < SPACES; p++) addrspace_unref(g_proc[p]->as);
    if (image_cache_live_count_for_test()) FAIL("%d images stay cached", image_cache_live_count_for_test());
    if (g_structs != structs) FAIL("%u structs are left", (u32)(g_structs - structs));
    if (g_nused != pages)     FAIL("%u pages are left", g_nused - pages);
    const struct { const char *what; u64 n; } seen[] = {
        { "calls", g_calls }, { "gaps", g_gaps }, { "pauses of a copy", g_copies }, { "turns after a drop", g_after_drops }, { "waits for a copy", g_copy_waits }, { "deaths", g_died }, { "refusals", g_refused },
        { "sessions", g_sessions }, { "pages read", g_read }, { "given back", g_given }, { "asked for on the way", g_asked }, { "steps", g_steps }, { "images found", image_cache_hits_for_test() },
        { "closed by a map", g_closed[MAP] }, { "by an unmap", g_closed[UNMAP] },
        { "by an exit", g_closed[EXIT] },
        { "by a fork that helped", g_closed[FORK] },    // what it took of another call's unmap
        { "by a session's end", g_closed[SESSION] }, { "by a pin's", g_closed[PIN] }, { "by the loss of a name", g_closed[NAME] } };
    printf("ok:");
    for (u32 i = 0; i < sizeof(seen) / sizeof(seen[0]); i++) printf("%s %llu %s", i ? "," : "", seen[i].n, seen[i].what);
    printf("\n");
    return 0;
}
