// Dev vtable + bestiary registry — kernel device infrastructure (P4-A).
//
// Per ARCHITECTURE.md §9.2 + ROADMAP §6.1. The bestiary is a
// sentinel-terminated array; dev_register appends; dev_init walks and
// invokes each ->init() hook once. devnone (kernel/devnone.c) is the
// no-op stub registered first; tests rely on it being lookup-able by
// dc='-' or name="none".
//
// Lookup is linear-scan (v1.0 has < 16 devs; cache-friendly). When
// dev count grows past the cache-line frontier (Phase 5+), upgrade
// to a small hash or RB-tree.

#include <thylacine/dev.h>
#include <thylacine/dev9p.h>
#include <thylacine/devcap.h>
#include <thylacine/devsrv.h>
#include <thylacine/extinction.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/devctl.h>
#include <thylacine/stalk.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../arch/arm64/uart.h"

// bestiary[] backing storage — sized to BESTIARY_MAX + 1 so the sentinel
// (NULL pointer at index dev_count) is always present. Iterators stop
// at the first NULL.
// POUNCE: the Dev.walk_attrs "backing does not implement the fused op"
// sentinel (see <thylacine/dev.h>). Address-compared only; never read or
// freed. Zero contents.
struct Walkqid dev_walk_attrs_unsupported;

struct Dev *bestiary[BESTIARY_MAX + 1];

static int  g_dev_count;
static bool g_dev_init_done;

// Tiny string-equality (no libc; no strcmp in the kernel surface).
// Returns true iff a and b name-equal as zero-terminated C strings.
static bool name_eq(const char *a, const char *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == '\0' && *b == '\0';
}

int dev_register(struct Dev *d) {
    if (!d)
        extinction("dev_register(NULL)");
    if (g_dev_count >= BESTIARY_MAX)
        extinction("dev_register: bestiary full (BESTIARY_MAX exceeded)");

    // #47 (audit F1): a Dev exposing .wstat_native MUST enforce rwx.
    // SYS_WSTAT's fd gate is kind-only since #47, so perm_wstat_check --
    // which runs only when perm_enforced -- is the ONLY write-authority
    // check on the metadata-mutation path. A wstat-capable
    // perm_enforced==false Dev would let ANY handle holder mutate its
    // metadata with no identity check; fail the boot rather than ship
    // that silently.
    if (d->wstat_native && !d->perm_enforced)
        extinction("dev_register: .wstat_native without .perm_enforced "
                   "(#47: perm_wstat_check is the only wstat authority gate)");

    // An exec image is served from the same Image cache a file mapping is, and
    // the phenotype maps executable files through the mapping cores: a Dev that
    // backs exec and refused mappings would be a contradiction (vote 113).
    if (d->may_back_exec && !d->may_back_mapping)
        extinction("dev_register: .may_back_exec without .may_back_mapping");

    // A message has no offset.
    if (d->whole_messages && d->seekable)
        extinction("dev_register: .whole_messages beside .seekable");
    if (d->held_pages && !d->fd_close)
        extinction("dev_register: .held_pages without the .fd_close that gives them back");
    if ((d->offer_kind || d->offers) && !d->held_pages)
        extinction("dev_register: .offer_kind or .offers without .held_pages");
    if (!d->read_now != !d->write_now)
        extinction("dev_register: .read_now or .write_now without the other");

    // #98: readiness that lives in a server is all three remote slots or none,
    // and never beside .poll. The poll core calls the release and the arm of any
    // Dev whose snapshot slot it used, so a partial set is a NULL call at the
    // first poll of such a file rather than a refusal here.
    if (d->poll_snapshot || d->poll_snapshot_release || d->poll_arm) {
        if (!d->poll_snapshot || !d->poll_snapshot_release || !d->poll_arm)
            extinction("dev_register: a remote-readiness slot without the other two");
        if (d->poll)
            extinction("dev_register: .poll beside the remote-readiness slots");
    }

    // Collision check — both dc and name must be unique. The bestiary's
    // primary lookup is by dc (the on-wire identity that walks/syscalls
    // dispatch through); name collisions are a separate confusion class.
    for (int i = 0; i < g_dev_count; i++) {
        if (bestiary[i]->dc == d->dc) {
            extinction("dev_register: dc collision (duplicate device character)");
        }
        if (name_eq(bestiary[i]->name, d->name)) {
            extinction("dev_register: name collision (duplicate device name)");
        }
    }

    d->devno = spoor_next_devno();

    int idx = g_dev_count;
    bestiary[idx] = d;
    g_dev_count++;
    bestiary[g_dev_count] = NULL;       // maintain the sentinel
    return idx;
}

#ifdef KERNEL_TESTS
struct Dev *dev_lookup_by_dc(int dc) {
    for (int i = 0; i < g_dev_count; i++) {
        if (bestiary[i]->dc == dc) return bestiary[i];
    }
    return NULL;
}

struct Dev *dev_lookup_by_name(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < g_dev_count; i++) {
        if (name_eq(bestiary[i]->name, name)) return bestiary[i];
    }
    return NULL;
}

int dev_count(void) {
    return g_dev_count;
}

struct Dev *dev_at(int i) {
    return bestiary[i];
}
#endif // KERNEL_TESTS

// Helper for dev_init's banner — print a small unsigned without going
// through uart_putdec's u64 widening (cheap enough at boot, but this
// keeps the banner string short).
static void dev_init_banner(int n) {
    uart_puts("  dev:  ");
    uart_putdec((u64)n);
    uart_puts(" registered (");
    for (int i = 0; i < g_dev_count; i++) {
        uart_puts(bestiary[i]->name);
        if (i + 1 < g_dev_count) uart_puts(", ");
    }
    uart_puts(")\n");
}

void dev_init(void) {
    if (g_dev_init_done)
        extinction("dev_init called twice");

    // Sequence per dev.h:
    //   1. spoor_init() — Spoor SLUB cache.
    //   2. dev_register(&devnone) — devnone is always first.
    //   3. dev_register the kernel-internal trivial Devs (P4-B + P6-pouch-
    //      devnodes for devfull). Order: cons first (so the boot banner
    //      could route through it; not yet, but the slot is reserved);
    //      then null / zero / full / random in alphabetical order for
    //      predictable bestiary iteration.
    //   4. Walk bestiary[] calling each non-NULL dev->init().
    spoor_init();

    dev_register(&devnone);
    dev_register(&devcons);
    dev_register(&devnull);
    dev_register(&devzero);
    dev_register(&devfull);
    dev_register(&devrandom);
    dev_register(&devnotes);        // P6-pouch-signals-impl: per-Proc note fd (dc='n')
    dev_register(&devproc);
    dev_register(&devctl);
    dev_register(&devramfs);
    dev_register(&devsrv);          // P5-corvus-srv: /srv service registry (dc='s')
    dev_register(&devcap);          // P5-hostowner-b: /cap elevation device (dc='k')
    dev_register(&devdev);          // #57b: /dev char-device directory (dc='d')
    dev_register(&devhw);           // Menagerie devhw: DTB inventory tree (dc='H')
    dev_register(&devpci);          // Menagerie 6b: /hw/pci mediated PCI topology (dc='P')
    dev_register(&devenv);          // G15: /env per-Proc environment (dc='E', Go Stage 4a)

    // Walk bestiary: dev->init() may itself dev_register additional
    // devs (e.g., a virtio probe that fans out to multiple instances).
    // Re-read g_dev_count each iteration so newly-registered devs get
    // their init() called too. We DO NOT call init() on a dev that
    // dev_register added during another dev's init() AGAIN — each dev
    // is initialized exactly once (i tracks the watermark).
    int initialized = 0;
    while (initialized < g_dev_count) {
        struct Dev *d = bestiary[initialized];
        if (d && d->init) {
            d->init();
        }
        initialized++;
    }

    g_dev_init_done = true;

    dev_init_banner(g_dev_count);
}

// =============================================================================
// Shared helpers for leaf-file Devs (P4-B).
// =============================================================================
//
// dev_simple_attach: alloc Spoor + populate qid. Caller picks the
// qtype — typically QTFILE for a single-file leaf, QTDIR for a Dev
// whose root is a directory.
struct Spoor *dev_simple_attach(struct Dev *d, u8 qtype) {
    struct Spoor *c = spoor_alloc(d);
    if (!c) return NULL;
    c->qid.path = 0;
    c->qid.vers = 0;
    c->qid.type = qtype;
    return c;
}

// dev_simple_open: mark COPEN, record omode, and start the cursor at 0 (Plan 9
// devopen). The Spoor being opened is a walk clone, and spoor_clone copied its
// source's offset: a directory's readdir cookie, or the place a mounted file's
// reader had reached.
struct Spoor *dev_simple_open(struct Spoor *c, int omode) {
    if (!c) return NULL;
    c->flag |= COPEN;
    c->mode = omode;
    c->offset = 0;
    return c;
}

bool dev_all_stored(struct Spoor *c) {
    (void)c;
    return true;
}

// dev_simple_close: clear COPEN. Per-Dev close hooks that need to
// release aux state should call dev_simple_close last (or first;
// order doesn't matter at v1.0 since aux is dev-private).
void dev_simple_close(struct Spoor *c) {
    if (!c) return;
    c->flag &= ~COPEN;
}

// spoor_open_errno -- the cause a FAILED Dev.open left behind, dispatched by Dev.
//
// A Dev.open returns a Spoor* with no room for an errno, so a Dev that wants to
// report a specific cause stashes it on the Spoor and the two open call sites
// (stalk's resolver tail + the single-hop SYS_WALK_OPEN) read it back through
// here. dev9p carries the server's bounded Rlerror ecode; devsrv carries a
// refused connect (T_E_ACCES -- the (U) connect gate, STALK-DESIGN section 5.2 /
// D8); devctl names the refusal of /ctl/power. Every other Dev has no channel and
// reads -1, which the call sites render as the generic EIO -- the pre-existing
// behaviour, unchanged.
//
// Dispatch on `dc` rather than probing each Dev's aux: each channel is gated on
// its own Dev char + magic, so a Spoor of the wrong Dev can never be coerced
// into the wrong private struct (a devsrv service-ref and a dev9p priv are both
// reached through `aux`).
s64 spoor_open_errno(struct Spoor *c) {
    if (!c) return -1;
    if (c->dc == DEV9P_DC) return dev9p_open_errno(c);
    if (c->dc == 's')      return devsrv_open_errno(c);   // devsrv's Dev char
    if (c->dc == 'C')      return devctl_open_errno(c);   // devctl's
    return -1;
}

void dev_walk_failed(int rc) {
    current_thread()->walk_errno = (u16)stalk_err_code(rc);
}

struct Walkqid *dev_walk(struct Spoor *c, struct Spoor *nc, const char **name, int nname,
                         int *why) {
    struct Thread *t = current_thread();
    t->walk_errno = 0;
    struct Walkqid *w = c->dev->walk(c, nc, name, nname);
    *why = w ? 0 : t->walk_errno;
    return w;
}

struct Walkqid *dev_walk_attrs(struct Spoor *c, struct Spoor *nc, const char **names,
                               const size_t *name_lens, int nname, struct t_stat *sts,
                               int *why) {
    struct Thread *t = current_thread();
    t->walk_errno = 0;
    struct Walkqid *w = c->dev->walk_attrs(c, nc, names, name_lens, nname, sts);
    *why = w ? 0 : t->walk_errno;
    return w;
}
