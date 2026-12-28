// FDT (Flattened Device Tree) parser — minimal hand-rolled.
//
// Reads the DTB QEMU loaded into RAM (typical address 0x48000000 on virt
// with 2 GiB RAM and no initrd). Spec: devicetree-specification.readthedocs.io
// v0.4 (mirrors Linux's Documentation/devicetree/booting-without-of.txt).
//
// On-disk format is big-endian; we byte-swap on read. ARM64 has the `rev`
// instruction which clang lowers __builtin_bswap32/64 to directly.

#include <thylacine/dtb.h>
#include <thylacine/page.h>          // pa_to_kva (P3-Bda relocation)
#include <thylacine/types.h>
#include <thylacine/visibility.h>

#include "../mm/phys.h"              // alloc_pages / free_pages (P3-Bda)

#include <stdint.h>

// FDT header (big-endian on disk; struct fields documented for reference;
// we never read this struct directly — only via byte-swapping accessors).
struct fdt_header_be {
    uint32_t magic;
    uint32_t totalsize;
    uint32_t off_dt_struct;
    uint32_t off_dt_strings;
    uint32_t off_mem_rsvmap;
    uint32_t version;
    uint32_t last_comp_version;
    uint32_t boot_cpuid_phys;
    uint32_t size_dt_strings;
    uint32_t size_dt_struct;
};

// How deep a node may lie. dtb_init refuses a deeper tree, so the per-depth stacks
// below hold every node.
#define DTB_MAX_DEPTH 16

// Internal cached state. Set by dtb_init(); read by all other entry points.
//
// `copy` is the kernel's own copy in the direct map once dtb_relocate_to_buffer
// has made it; before that the blob is read where firmware put it, through the
// TTBR0 identity map.
static struct {
    bool ready;
    enum dtb_health health;
    paddr_t base;
    uint8_t *copy;
    uint32_t totalsize;
    uint32_t off_struct;
    uint32_t off_strings;
    uint32_t off_reserve;
    uint32_t size_struct;
    uint32_t size_strings;
} g_dtb;

// ---------------------------------------------------------------------------
// Byte-swap helpers. ARM64's REV instruction is one cycle.
// ---------------------------------------------------------------------------

static inline uint32_t be32_to_host(uint32_t v) {
    return __builtin_bswap32(v);
}

static inline uint32_t host_to_be32(uint32_t v) {
    return __builtin_bswap32(v);
}

// Read a big-endian u32 from a (possibly unaligned) byte pointer.
//
// IMPORTANT (P1-A through P1-C entry): the MMU is off and all kernel data
// accesses are Device-nGnRnE memory. Device memory mandates natural
// alignment for the access width — an unaligned 4/8/16-byte load faults.
// The DTB structure block is only guaranteed 4-byte-aligned, so we
// constrain every load to 4 bytes via a `volatile` u32 pointer read,
// preventing the compiler from fusing adjacent calls into a wider
// (potentially-misaligned) access. We've observed clang doing exactly
// that fusion when two be32_loads are inlined in close proximity, with
// the resulting `ldr x_, [x_]` faulting on Device memory.
//
// Once the MMU is on (P1-C+) and Normal-WB cacheable memory is in use
// for kernel data, this constraint can be relaxed; for now, volatile
// is the cheapest way to guarantee correctness.
static inline uint32_t be32_load(const void *p) {
    uint32_t v = *(const volatile uint32_t *)p;
    return be32_to_host(v);
}

// ---------------------------------------------------------------------------
// Minimal helpers (no libc).
// ---------------------------------------------------------------------------

static inline size_t k_strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

// Bounded strlen: stops at `max` even with no NUL, so that an unterminated
// string of the blob is a clean refusal and not a read past its end.
static inline size_t k_strnlen(const char *s, size_t max) {
    size_t n = 0;
    while (n < max && s[n]) n++;
    return n;
}

static inline bool k_streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

// True iff the NUL-terminated string `needle` appears in the NUL-separated
// list of strings in `[buf, buf+len)`. The DTB's "compatible" property is
// a list of NUL-terminated strings packed back-to-back; we scan it linearly.
static bool k_strneq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i]) return false;
    return true;
}

static bool stringlist_contains(const char *buf, uint32_t len, const char *needle) {
    uint32_t i = 0;
    while (i < len) {
        const char *entry = buf + i;
        if (k_streq(entry, needle)) {
            return true;
        }
        // Advance past this entry's NUL.
        size_t l = k_strlen(entry);
        i += (uint32_t)(l + 1);
    }
    return false;
}

// ---------------------------------------------------------------------------
// Header validation.
// ---------------------------------------------------------------------------

static inline uint32_t align4(uint32_t n) {
    return (n + 3u) & ~3u;
}

// Whether the structure block is one whole tree. Every other function of this
// file stands on it: they walk without a bound of their own, and stop at a
// malformed token as they do at the end. So: one root, and at offset 0, which is
// how DTB_NODE_ROOT names it; every name ends and every value lies inside its
// block; a node's properties come before its children; no node is deeper than the
// stacks here; the end token closes the block.
//
// It runs with the MMU off: words are loaded aligned, everything else by bytes.
static bool tree_is_whole(const uint8_t *tree, const char *strings) {
    const uint32_t size = g_dtb.size_struct, nstrings = g_dtb.size_strings;
    uint32_t depth = 0, last = FDT_NOP;
    for (uint32_t at = 0; size - at >= 4; ) {
        const uint32_t tok = be32_load(tree + at);
        at += 4;
        switch (tok) {
        case FDT_NOP:
            continue;
        case FDT_BEGIN_NODE: {
            if (depth == 0 && at != 4) return false;
            if (++depth > DTB_MAX_DEPTH) return false;
            const uint32_t left = size - at;
            const size_t l = k_strnlen((const char *)tree + at, left);
            if (l == left) return false;
            at += align4((uint32_t)l + 1u);     // size is a multiple of 4, so at <= size
            break;
        }
        case FDT_END_NODE:
            if (depth == 0) return false;
            depth--;
            break;
        case FDT_PROP: {
            // One in front of the root or behind it fails at the root's own check or here.
            if (last == FDT_END_NODE || size - at < 8) return false;
            const uint32_t len = be32_load(tree + at), nameoff = be32_load(tree + at + 4);
            at += 8;
            if (len > size - at) return false;
            at += align4(len);
            if (nameoff >= nstrings) return false;
            const uint32_t left = nstrings - nameoff;
            if (k_strnlen(strings + nameoff, left) == left) return false;
            break;
        }
        case FDT_END:
            return depth == 0 && last == FDT_END_NODE && at == size;
        default:
            return false;
        }
        last = tok;
    }
    return false;
}

// Whether [a, a_end) and [b, b_end) have a byte in common.
static inline bool meet(uint64_t a, uint64_t a_end, uint64_t b, uint64_t b_end) {
    return a < b_end && b < a_end;
}

// The header's table of reserved memory ends with an entry of zeros, inside the
// blob and before another block: zeros of theirs are no end of this table. (Its
// entries are pairs of 64-bit values, on eight bytes.)
static bool reserves_end(const uint8_t *blob) {
    const uint64_t from = g_dtb.off_reserve;
    const uint64_t tree = g_dtb.off_struct, names = g_dtb.off_strings;
    for (uint64_t at = from; at + 16 <= g_dtb.totalsize; at += 16) {
        if (meet(from, at + 16, tree, tree + g_dtb.size_struct) ||
            meet(from, at + 16, names, names + g_dtb.size_strings)) return false;
        const uint8_t *e = blob + at;
        if ((be32_load(e) | be32_load(e + 4) | be32_load(e + 8) | be32_load(e + 12)) == 0)
            return true;
    }
    return false;
}

static enum dtb_health examine(paddr_t base) {
    if (base == 0) return DTB_ABSENT;
    // Linux's boot protocol for arm64 gives both bounds; a word at an address of
    // four and an odd word would fault here with the MMU off.
    if ((base & 7u) != 0) return DTB_MISPLACED;

    const uint8_t *blob = (const uint8_t *)(uintptr_t)base;
    const struct fdt_header_be *hdr = (const struct fdt_header_be *)(uintptr_t)base;
    if (be32_to_host(hdr->magic) != FDT_MAGIC) return DTB_NOT_A_TREE;
    // Version 17 is what we read; a tree says itself how old a reader may be.
    if (be32_to_host(hdr->version) < 17 || be32_to_host(hdr->last_comp_version) > 17)
        return DTB_VERSION;

    g_dtb.base         = base;
    g_dtb.totalsize    = be32_to_host(hdr->totalsize);
    g_dtb.off_struct   = be32_to_host(hdr->off_dt_struct);
    g_dtb.off_strings  = be32_to_host(hdr->off_dt_strings);
    g_dtb.off_reserve  = be32_to_host(hdr->off_mem_rsvmap);
    g_dtb.size_struct  = be32_to_host(hdr->size_dt_struct);
    g_dtb.size_strings = be32_to_host(hdr->size_dt_strings);

    const uint64_t total = g_dtb.totalsize, head = sizeof(struct fdt_header_be);
    const uint64_t tree = g_dtb.off_struct, tree_end = tree + g_dtb.size_struct;
    const uint64_t names = g_dtb.off_strings, names_end = names + g_dtb.size_strings;
    if (total > DTB_SIZE_MAX) return DTB_BLOCKS;
    if (tree < head || tree_end > total || names < head || names_end > total) return DTB_BLOCKS;
    if (meet(tree, tree_end, names, names_end)) return DTB_BLOCKS;
    if (((tree | tree_end) & 3u) != 0) return DTB_BLOCKS;
    if (g_dtb.off_reserve < head || (g_dtb.off_reserve & 7u) != 0 || !reserves_end(blob))
        return DTB_RESERVES;
    return tree_is_whole(blob + tree, (const char *)blob + names) ? DTB_SOUND : DTB_STRUCTURE;
}

// It reads the blob at its physical address: with the MMU off, or through the
// TTBR0 identity map. dtb_relocate_to_buffer, called once pages can be had, copies
// it into the direct map, and that identity map is needed no longer.
bool dtb_init(paddr_t base) {
    g_dtb.ready  = false;
    g_dtb.copy   = NULL;
    g_dtb.health = examine(base);
    g_dtb.ready  = g_dtb.health == DTB_SOUND;
    return g_dtb.ready;
}

enum dtb_health dtb_health(void) {
    return g_dtb.health;
}

bool dtb_is_ready(void) {
    return g_dtb.ready;
}

u32 dtb_get_total_size(void) {
    return g_dtb.ready ? g_dtb.totalsize : 0;
}

// =============================================================================
// P3-Bda: DTB relocation to a kernel-allocated buffer.
// =============================================================================
//
// Pre-relocation, dtb_struct_base / dtb_strings_base read the DTB blob
// at its original PA via TTBR0 identity (PA-as-VA). This works at P3-Bca
// because TTBR0 identity is alive from boot, but BLOCKS retiring TTBR0
// identity entirely.
//
// Post-relocation:
//   1. The DTB blob has been copied byte-for-byte to a buddy-allocated
//      buffer (size = ceil(totalsize / PAGE_SIZE) pages, KP_ZERO so any
//      tail past totalsize is zeroed).
//   2. g_dtb.copy points to the buffer in the direct map, and dtb_blob
//      answers it from then on.
//
// The original PA's data is still readable via TTBR0 identity until P3-Bd
// retires that mapping; after retirement, ONLY the buffer is reachable
// — and the parser doesn't care because it's all KVA-relative now.
//
// At v1.0 P3-Bda this runs once at boot from boot_main (post-phys_init).
// Idempotent on re-call (no-op if already relocated). Forward-compat:
// Phase 5+ may need to relocate again if the kernel virtual layout
// changes (e.g., late KASLR re-randomization).

// Compute the smallest order N such that 2^N pages cover `bytes`.
static unsigned bytes_to_order(u64 bytes) {
    if (bytes == 0) return 0;
    u64 pages = (bytes + PAGE_SIZE - 1) >> PAGE_SHIFT;
    if (pages == 1) return 0;
    // Round up to next power of two.
    unsigned order = 0;
    u64 p = 1;
    while (p < pages) {
        p <<= 1;
        order++;
    }
    return order;
}

bool dtb_relocate_to_buffer(void) {
    if (!g_dtb.ready)     return false;
    if (g_dtb.copy)       return true;          // idempotent

    // Allocate enough buddy pages to hold `totalsize` bytes. Real DTBs
    // are tiny: QEMU virt ≈ 1 KiB; bare metal ≈ 30 KiB. order=0 covers
    // up to 4 KiB; order=3 up to 32 KiB; etc.
    unsigned order = bytes_to_order(g_dtb.totalsize);
    struct page *buf_pg = alloc_pages(order, KP_ZERO);
    if (!buf_pg) return false;

    // Copy bytes from original PA (read via TTBR0 identity — still alive
    // at this point in boot) to buffer (write via direct-map KVA).
    paddr_t buf_pa = page_to_pa(buf_pg);
    uint8_t *buf_kva = (uint8_t *)pa_to_kva(buf_pa);
    const uint8_t *src = (const uint8_t *)(uintptr_t)g_dtb.base;

    for (uint32_t i = 0; i < g_dtb.totalsize; i++) {
        buf_kva[i] = src[i];
    }

    g_dtb.copy = buf_kva;
    return true;
}

// ---------------------------------------------------------------------------
// Structure-block walker.
//
// The structure block is a sequence of tokens (4-byte big-endian):
//   FDT_BEGIN_NODE name<NUL> [pad to 4-byte align]      open node
//   FDT_PROP       u32 len  u32 nameoff  bytes[len] [pad]    property
//   FDT_NOP                                              skip
//   FDT_END_NODE                                         close node
//   FDT_END                                              end of structure
//
// dtb_init has shown that the block is one whole tree, so the walker asks
// nothing of it. We walk it with a simple loop. Callers express what they want via small
// callback-style helpers below (find compatible, get reg, etc.).
// ---------------------------------------------------------------------------

static const uint8_t *dtb_blob(void) {
    return g_dtb.copy ? g_dtb.copy : (const uint8_t *)(uintptr_t)g_dtb.base;
}

static const uint8_t *dtb_struct_base(void) {
    return dtb_blob() + g_dtb.off_struct;
}

static const char *dtb_strings_base(void) {
    return (const char *)dtb_blob() + g_dtb.off_strings;
}

// Walker state. Tracks current position in the structure block + the
// current node depth (for nested children).
struct fdt_walker {
    const uint8_t *cur;       // current byte in struct block
    const uint8_t *end;       // one past struct block end
    int depth;                // BEGIN/END_NODE depth, root = 0 inside
};

static void walker_start(struct fdt_walker *w) {
    w->cur = dtb_struct_base();
    w->end = w->cur + g_dtb.size_struct;
    w->depth = 0;
}

// Decode the next token. Returns the token (FDT_*) or 0 if past end.
// Advances w->cur to the byte after this token's data.
//
// On FDT_BEGIN_NODE: *out_name is the node's unit-name.
// On FDT_PROP: *out_propname / *out_propdata / *out_proplen are populated.
static uint32_t walker_next(struct fdt_walker *w,
                            const char **out_name,
                            const char **out_propname,
                            const uint8_t **out_propdata,
                            uint32_t *out_proplen) {
    while (w->cur + 4 <= w->end) {
        uint32_t tok = be32_load(w->cur);
        w->cur += 4;
        switch (tok) {
        case FDT_BEGIN_NODE: {
            const char *name = (const char *)w->cur;
            size_t l = k_strlen(name);
            w->cur += align4((uint32_t)(l + 1));
            w->depth++;
            if (out_name) *out_name = name;
            return FDT_BEGIN_NODE;
        }
        case FDT_END_NODE:
            w->depth--;
            return FDT_END_NODE;
        case FDT_PROP: {
            uint32_t len     = be32_load(w->cur);     w->cur += 4;
            uint32_t nameoff = be32_load(w->cur);     w->cur += 4;
            const uint8_t *data = w->cur;
            w->cur += align4(len);
            if (out_propname) *out_propname = dtb_strings_base() + nameoff;
            if (out_propdata) *out_propdata = data;
            if (out_proplen)  *out_proplen  = len;
            return FDT_PROP;
        }
        case FDT_NOP:
            continue;          // skip and try the next token
        case FDT_END:
            return FDT_END;
        default:
            return FDT_END;
        }
    }
    return FDT_END;
}

// ---------------------------------------------------------------------------
// A node's properties, its registers, and the nodes of a kind.
// ---------------------------------------------------------------------------

// s, a whole string, is the n bytes of `name` and nothing more.
static bool is_name(const char *s, const char *name, size_t n) {
    return k_strneq(s, name, n) && s[n] == '\0';
}

static u32 prop_be32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}
// Tri-state: absent=0, present=1, malformed/duplicate=-1. Optional
// properties must not turn malformed firmware into a default value.
// `name` is n bytes long and need not end there.
static int prop_named(u32 node, const char *name, size_t n, const u8 **data, u32 *len) {
    const char *own, *prop = NULL; u32 ownlen;
    if (!dtb_node_at(node, &own, &ownlen)) return 0;
    const u8 *p = NULL; u32 bytes = 0;
    bool found = false;
    // A node's properties come before its children (tree_is_whole), so nothing below it
    // is walked: before the MMU is on, every word costs an access to the memory itself.
    struct fdt_walker w = { (const u8 *)own + align4(ownlen + 1u), dtb_struct_base() + g_dtb.size_struct, 0 };
    while (walker_next(&w, NULL, &prop, &p, &bytes) == FDT_PROP) {
        if (!is_name(prop, name, n)) continue;
        if (found) return -1; // duplicate property is not absence
        *data = p; *len = bytes; found = true;
    }
    return found;
}
static int node_prop(u32 node, const char *name, const u8 **data, u32 *len) {
    return prop_named(node, name, k_strlen(name), data, len);
}
static bool node_u32(u32 node, const char *name, u32 *value) {
    const u8 *p; u32 len;
    if (node_prop(node, name, &p, &len) != 1 || len != 4) return false;
    *value = prop_be32(p); return true;
}
bool dtb_node_compat(u32 node, const char *compat) {
    const u8 *p; u32 len;
    if (node_prop(node, "compatible", &p, &len) != 1) return false;
    // Unlike the early parser's trusted string helper, bound every string.
    for (u32 off = 0; off < len;) {
        u32 end = off;
        while (end < len && p[end]) end++;
        if (end == len) return false;
        if (k_strlen(compat) == end - off && k_streq((const char *)p + off, compat))
            return true;
        off = end + 1;
    }
    return false;
}
static u64 prop_cells(const u8 *p, u32 cells) {
    return cells == 1 ? prop_be32(p) : ((u64)prop_be32(p) << 32) | prop_be32(p + 4);
}
// The value is one string and nothing more.
static bool one_string(const u8 *p, u32 len) {
    return len != 0 && k_strnlen((const char *)p, len) == len - 1;
}
static bool prop_says(const u8 *p, u32 len, const char *word) {
    return one_string(p, len) && k_streq((const char *)p, word);
}
enum dtb_state dtb_node_state(u32 node) {
    enum dtb_state state = DTB_STATE_ON;
    if (!g_dtb.ready) return DTB_STATE_OTHER;
    for (u32 depth = 0; depth < DTB_MAX_DEPTH; depth++) {
        const u8 *p; u32 len;
        const int status = node_prop(node, "status", &p, &len);
        if (status == 1 && prop_says(p, len, "disabled")) return DTB_STATE_OFF;
        if (status < 0 || (status == 1 && !prop_says(p, len, "okay") && !prop_says(p, len, "ok")))
            state = DTB_STATE_OTHER;
        if (node == DTB_NODE_ROOT) return state;
        u32 parent;
        if (!dtb_node_parent(node, &parent) || parent == node) break;
        node = parent;
    }
    return DTB_STATE_OTHER;
}
bool dtb_node_enabled(u32 node) {
    return dtb_node_state(node) == DTB_STATE_ON;
}

// The unit-address widths of a bus. False when one is given wrongly. A width that
// is given and is neither 1 nor 2 is no CPU address (PCI has three cells, a CPU
// or an I2C bus no size): *usable is false then.
static bool bus_widths(u32 bus, u32 *ac, u32 *sc, bool *usable) {
    static const char names[2][15] = { "#address-cells", "#size-cells" };
    u32 *const out[2] = { ac, sc };
    *usable = true;
    for (u32 i = 0; i < 2; i++) {
        const u8 *p; u32 len;
        int present = node_prop(bus, names[i], &p, &len);
        if (present < 0 || (present && len != 4)) return false;
        *out[i] = present ? prop_be32(p) : (i == 0 ? 2u : 1u);
        if (*out[i] != 1 && *out[i] != 2) *usable = false;
    }
    return true;
}

// [a, a + n) does not wrap; the empty range at the very top is refused too.
static bool range_holds(u64 a, u64 n) {
    return a <= ~0ull - n;
}

// `bus` is the node's parent, here and in reg_on.
static int reg_tuples(u32 node, u32 bus, u32 *ac, u32 *sc, const u8 **reg) {
    u32 len; bool usable;
    int present = node_prop(node, "reg", reg, &len);
    if (present == 0) return 0;
    if (present < 0 || !bus_widths(bus, ac, sc, &usable)) return -1;
    if (!usable) return 0;
    const u32 tuple = (*ac + *sc) * 4;
    return len % tuple == 0 ? (int)(len / tuple) : -1;
}

int dtb_node_regs(u32 node) {
    u32 bus, ac, sc; const u8 *reg;
    return dtb_node_parent(node, &bus) && node != bus ? reg_tuples(node, bus, &ac, &sc, &reg) : 0;
}

static enum dtb_reg reg_on(u32 node, u32 bus, u32 idx, u64 *pa, u64 *size) {
    u32 ac, sc, len; const u8 *p;
    const int tuples = reg_tuples(node, bus, &ac, &sc, &p);
    if (tuples < 0) return DTB_REG_BAD;
    if (idx >= (u32)tuples) return DTB_REG_NONE;
    p += (size_t)idx * (ac + sc) * 4;
    u64 addr = prop_cells(p, ac);
    const u64 bytes = prop_cells(p + ac * 4, sc);
    if (bytes == 0) return DTB_REG_NONE;
    if (!range_holds(addr, bytes)) return DTB_REG_BAD;

    // Up through every bus. The tree is no deeper than DTB_MAX_DEPTH.
    while (bus != DTB_NODE_ROOT) {
        u32 parent, pac, psc; bool usable;
        if (!dtb_node_parent(bus, &parent) || !bus_widths(parent, &pac, &psc, &usable))
            return DTB_REG_BAD;
        // A bus without `ranges` cannot be reached by the CPU, nor one behind a
        // parent whose addresses are no CPU addresses.
        if (!usable || node_prop(bus, "ranges", &p, &len) != 1) return DTB_REG_BAD;
        if (len != 0) {
            const u32 stride = (ac + pac + sc) * 4;
            if (len % stride) return DTB_REG_BAD;
            bool found = false; u64 host = 0;
            for (u32 off = 0; off < len; off += stride) {
                const u64 child = prop_cells(p + off, ac);
                const u64 there = prop_cells(p + off + ac * 4, pac);
                const u64 span  = prop_cells(p + off + (ac + pac) * 4, sc);
                if (span == 0) continue;
                if (!range_holds(child, span) || !range_holds(there, span)) return DTB_REG_BAD;
                if (!meet(addr, addr + bytes, child, child + span)) continue;
                // One window holds the whole tuple, and no other any byte of it.
                if (found || addr < child || bytes > span - (addr - child)) return DTB_REG_BAD;
                found = true;
                host = there + (addr - child);
            }
            if (!found) return DTB_REG_BAD;
            addr = host;
        } else if (ac != pac || sc != psc) {
            return DTB_REG_BAD;                 // identity between unlike widths says nothing
        }
        bus = parent; ac = pac; sc = psc;
    }
    *pa = addr;
    *size = bytes;
    return DTB_REG_OK;
}

enum dtb_reg dtb_node_reg(u32 node, u32 idx, u64 *pa, u64 *size) {
    u32 bus;
    if (!pa || !size) return DTB_REG_BAD;
    return dtb_node_parent(node, &bus) && node != bus ? reg_on(node, bus, idx, pa, size) : DTB_REG_NONE;
}

bool dtb_next_node(u32 *node) {
    if (!g_dtb.ready || !node) return false;
    struct fdt_walker w;
    walker_start(&w);
    if (*node != DTB_NODE_NONE) {
        const char *nm; u32 nl;
        if (!dtb_node_at(*node, &nm, &nl)) return false;
        w.cur = (const uint8_t *)nm + align4(nl + 1u);
    }
    for (;;) {
        const char *name = NULL;
        uint32_t tok = walker_next(&w, &name, NULL, NULL, NULL);
        if (tok == FDT_END) return false;
        if (tok != FDT_BEGIN_NODE) continue;
        *node = (u32)((const uint8_t *)name - dtb_struct_base()) - 4u;
        return true;
    }
}

bool dtb_next_compat(const char *compat, u32 *node) {
    if (!compat) return false;
    while (dtb_next_node(node))
        if (dtb_node_compat(*node, compat)) return true;
    return false;
}

// The same, over the enabled ones.
static bool next_enabled(const char *compat, u32 *node) {
    while (dtb_next_compat(compat, node))
        if (dtb_node_enabled(*node)) return true;
    return false;
}

bool dtb_first_enabled(const char *compat, u32 *node) {
    if (!node) return false;
    *node = DTB_NODE_NONE;
    return next_enabled(compat, node);
}

bool dtb_get_compat_reg(const char *compat, u64 *base, u64 *size) {
    return dtb_get_compat_reg_n(compat, 0, base, size);
}

// The first enabled node of the kind answers, or none does: a later node is
// another device, not a second opinion on this one.
bool dtb_get_compat_reg_n(const char *compat, u32 idx, u64 *base, u64 *size) {
    u32 node = DTB_NODE_NONE;
    return next_enabled(compat, &node) && dtb_node_reg(node, idx, base, size) == DTB_REG_OK;
}

u32 dtb_for_each_compat_reg(const char *compat, dtb_compat_cb cb, void *arg) {
    if (!cb) return 0;
    u32 node = DTB_NODE_NONE, matches = 0;
    while (next_enabled(compat, &node)) {
        u64 base, size;
        if (dtb_node_reg(node, 0, &base, &size) != DTB_REG_OK) continue;
        if (cb(matches++, base, size, arg) != 0) break;
    }
    return matches;
}

bool dtb_has_compat(const char *compat) {
    u32 node = DTB_NODE_NONE;
    return next_enabled(compat, &node);
}

// ---------------------------------------------------------------------------
// The console that firmware names.
// ---------------------------------------------------------------------------

// The property over all nodes of that name at the root: there twice is no answer, as
// within one node.
static int root_prop(const char *top, const char *name, size_t n, const u8 **data, u32 *len) {
    struct dtb_node_entry e;
    int found = 0;
    for (u32 at = 0; dtb_node_iter(DTB_NODE_ROOT, &at, &e); ) {
        if (!e.is_node || !k_streq(e.name, top)) continue;
        const int here = prop_named(e.off, name, n, data, len);
        if (here < 0 || (here && found)) return -1;
        found += here;
    }
    return found;
}

// One step of a path: the child with this whole name, or, when the step leaves the unit
// address out, the only one that has it before its '@'.
static bool child_named(u32 node, const char *step, u32 n, u32 *child) {
    struct dtb_node_entry e;
    u32 whole = 0, part = 0;
    for (u32 at = 0; dtb_node_iter(node, &at, &e); ) {
        if (!e.is_node) continue;
        if (is_name(e.name, step, n)) {
            whole++;
            *child = e.off;
        } else if (whole == 0 && e.namelen > n && e.name[n] == '@' && k_strneq(e.name, step, n)) {
            part++;
            *child = e.off;
        }
    }
    return whole == 1 || (whole == 0 && part == 1);
}

static bool node_at_path(const char *path, u32 n, u32 *node) {
    if (n == 0 || path[0] != '/') return false;
    u32 at = DTB_NODE_ROOT;
    for (u32 i = 1, end; i < n; i = end + 1) {
        for (end = i; end < n && path[end] != '/'; end++) { }
        if (end == i || !child_named(at, path + i, end - i, &at)) return false;
    }
    *node = at;
    return true;
}

enum dtb_reg dtb_stdout(u32 *node) {
    if (!g_dtb.ready || !node) return DTB_REG_BAD;
    static const char name[] = "stdout-path";
    const u8 *p; u32 len;
    const int named = root_prop("chosen", name, sizeof(name) - 1, &p, &len);
    if (named == 0) return DTB_REG_NONE;
    if (named < 0 || !one_string(p, len)) return DTB_REG_BAD;
    u32 n = 0;
    while (n < len - 1 && p[n] != ':') n++;         // the speed and the like come behind it
    if (p[0] != '/') {
        if (root_prop("aliases", (const char *)p, n, &p, &len) != 1 || !one_string(p, len)) return DTB_REG_BAD;
        n = len - 1;
    }
    return node_at_path((const char *)p, n, node) ? DTB_REG_OK : DTB_REG_BAD;
}

// ---------------------------------------------------------------------------
// What memory there is, and what firmware keeps of it.
// ---------------------------------------------------------------------------

enum dtb_reg dtb_next_memory(struct dtb_memory *m) {
    if (!g_dtb.ready || !m) return DTB_REG_BAD;
    for (;;) {
        if (m->node != DTB_NODE_NONE) {
            u32 ac, sc; const u8 *reg;
            const int tuples = reg_tuples(m->node, DTB_NODE_ROOT, &ac, &sc, &reg);
            if (tuples < 0) return DTB_REG_BAD;
            while (m->tuple < (u32)tuples) {
                const enum dtb_reg r = reg_on(m->node, DTB_NODE_ROOT, m->tuple++, &m->pa, &m->size);
                if (r != DTB_REG_NONE) return r;
            }
        }
        struct dtb_node_entry e;
        const u8 *type; u32 len;
        int typed;
        do {
            if (!dtb_node_iter(DTB_NODE_ROOT, &m->at, &e)) return DTB_REG_NONE;
            typed = e.is_node ? node_prop(e.off, "device_type", &type, &len) : 0;
            if (typed < 0) return DTB_REG_BAD;
        } while (!typed || !prop_says(type, len, "memory"));
        m->node = e.off;
        m->tuple = 0;
        m->ours = dtb_node_enabled(e.off);
    }
}

enum dtb_reg dtb_next_memreserve(u32 *next, u64 *pa, u64 *size) {
    if (!g_dtb.ready || !next || !pa || !size) return DTB_REG_BAD;
    // reserves_end has shown that the entry of zeros comes before the blob ends.
    for (;;) {
        const u8 *e = dtb_blob() + g_dtb.off_reserve + *next * 16u;
        *pa = prop_cells(e, 2);
        *size = prop_cells(e + 8, 2);
        if (*pa == 0 && *size == 0) return DTB_REG_NONE;
        (*next)++;
        if (*size != 0) return range_holds(*pa, *size) ? DTB_REG_OK : DTB_REG_BAD;
    }
}

bool dtb_next_reserved(struct dtb_reserved *r) {
    if (!g_dtb.ready || !r) return false;
    struct dtb_node_entry e;
    for (;;) {
        while (r->parent != DTB_NODE_ROOT && dtb_node_iter(r->parent, &r->at, &e)) {
            const u8 *p; u32 len;
            if (!e.is_node || dtb_node_state(e.off) == DTB_STATE_OFF) continue;
            r->node     = e.off;
            r->name     = e.name;
            r->placed   = node_prop(e.off, "reg", &p, &len) != 0;
            // A property that is there twice counts as there: both only hold back.
            r->nomap    = node_prop(e.off, "no-map", &p, &len) != 0;
            r->reusable = node_prop(e.off, "reusable", &p, &len) != 0;
            return true;
        }
        // Every node of that name counts: a second one passed over would be memory
        // that firmware keeps and we give out.
        do {
            if (!dtb_node_iter(DTB_NODE_ROOT, &r->top, &e)) return false;
        } while (!e.is_node || !k_streq(e.name, "reserved-memory"));
        r->parent = e.off;
        r->at = 0;
    }
}

enum dtb_reg dtb_next_release(u32 *node, u64 *pa) {
    if (!pa) return DTB_REG_BAD;
    while (dtb_next_node(node)) {
        const u8 *p; u32 len;
        const int present = node_prop(*node, "cpu-release-addr", &p, &len);
        if (present == 0) continue;
        if (present < 0 || len != 8) return DTB_REG_BAD;
        *pa = prop_cells(p, 2);
        return (*pa & 7u) == 0 ? DTB_REG_OK : DTB_REG_BAD;
    }
    return DTB_REG_NONE;
}

// =============================================================================
// Generic named-property reader + PCI INTx routing / MMIO window (pci-1a).
// =============================================================================

VISIBLE_IF_KERNEL_TESTS
bool dtb_get_compat_prop(const char *compat, const char *prop,
                         const uint8_t **out_data, uint32_t *out_len) {
    if (!prop || !out_data || !out_len) return false;
    u32 node = DTB_NODE_NONE;
    while (next_enabled(compat, &node))
        if (node_prop(node, prop, out_data, out_len) == 1) return true;
    return false;
}

#define DTB_PCI_COMPAT       "pci-host-ecam-generic"
#define DTB_PCI_CHILD_MAX    8u      // sane cap on interrupt-map-mask cells
#define DTB_GIC_INT_CELLS    3u      // GIC <type intid flags> (universal)
#define DTB_GIC_SPI_TYPE     0u      // first interrupt cell: 0 = SPI
#define DTB_GIC_SPI_BASE     32u     // GIC INTID = 32 + SPI number
#define DTB_GIC_SPI_COUNT    988u    // INTIDs 32..1019
#define DTB_GIC_PPI_TYPE     1u      // private: INTIDs 16..31
#define DTB_GIC_PPI_BASE     16u
#define DTB_GIC_PPI_COUNT    16u
// The low nibble of the flags is the trigger sense: 1 = edge-rising, 2 = edge-falling,
// 4 = level-high, 8 = level-low (Linux dt-bindings/interrupt-controller/irq.h). A shared
// line of a GIC has the first or the third.
#define DTB_IRQ_SENSE_MASK   0xfu
#define DTB_IRQ_EDGE_RISING  0x1u
#define DTB_IRQ_LEVEL_HIGH   0x4u
// The timer's interrupts: the secure one, the physical one, the virtual one, the hypervisor's.
#define DTB_TIMER_VIRTUAL    2u

// The one node that has this phandle; none when two do, or when one in the tree is no number.
static bool node_by_phandle(u32 phandle, u32 *out) {
    if (phandle == 0 || phandle == 0xffffffffu) return false;
    u32 found = 0;
    for (u32 node = DTB_NODE_NONE; dtb_next_node(&node); ) {
        const u8 *p; u32 len;
        const int has = node_prop(node, "phandle", &p, &len);
        if (has < 0 || (has && len != 4)) return false;
        if (!has || prop_be32(p) != phandle) continue;
        if (found++) return false;
        *out = node;
    }
    return found == 1;
}

static bool is_gic(u32 node) {
    return dtb_node_compat(node, "arm,gic-v3") || dtb_node_compat(node, "arm,gic-400") ||
           dtb_node_compat(node, "arm,cortex-a15-gic");
}

// Where a node's `interrupts` go, and how many cells each has: up the tree, by
// `interrupt-parent` where a node has one, to the first that has #interrupt-cells.
static bool interrupt_parent(u32 node, u32 *controller, u32 *cells) {
    for (u32 step = 0; step < 2 * DTB_MAX_DEPTH; step++) {
        const u8 *p; u32 len, up;
        const int named = node_prop(node, "interrupt-parent", &p, &len);
        if (named < 0 || (named && len != 4)) return false;
        if (named) {
            if (!node_by_phandle(prop_be32(p), &up)) return false;
        } else if (node == DTB_NODE_ROOT || !dtb_node_parent(node, &up)) {
            return false;
        }
        const int counts = node_prop(up, "#interrupt-cells", &p, &len);
        if (counts < 0 || (counts && len != 4)) return false;
        if (counts) {
            *controller = up;
            *cells = prop_be32(p);
            return true;
        }
        node = up;
    }
    return false;                       // the handles lead round in a circle
}

// The `idx`th of a node's `interrupts`: the cells of its type, its number and its flags.
static const u8 *node_interrupt(u32 node, u32 gic, u32 idx) {
    const u8 *p; u32 len, controller, cells;
    // Where a node has this one it counts instead of the other, and nothing here reads it.
    if (node_prop(node, "interrupts-extended", &p, &len) != 0) return NULL;
    if (node_prop(node, "interrupts", &p, &len) != 1) return NULL;
    if (!interrupt_parent(node, &controller, &cells) || controller != gic) return NULL;
    // A GICv3 may have a fourth, for a private one that only some of the CPUs have.
    if (cells != DTB_GIC_INT_CELLS && (cells != DTB_GIC_INT_CELLS + 1u || !dtb_node_compat(gic, "arm,gic-v3"))) return NULL;
    const u32 entry = cells * 4u;
    if (len % entry != 0 || idx >= len / entry) return NULL;
    p += (size_t)idx * entry;
    return cells > DTB_GIC_INT_CELLS && prop_be32(p + 12) != 0 ? NULL : p;
}

bool dtb_timer_ppi(u32 gic, u32 *out_intid) {
    u32 node, len; const u8 *p;
    if (!out_intid || !dtb_first_enabled("arm,armv8-timer", &node)) return false;
    // With names the order is the tree's own, and nothing here reads them.
    if (node_prop(node, "interrupt-names", &p, &len) != 0) return false;
    p = node_interrupt(node, gic, DTB_TIMER_VIRTUAL);
    if (!p || prop_be32(p) != DTB_GIC_PPI_TYPE || prop_be32(p + 4) >= DTB_GIC_PPI_COUNT) return false;
    *out_intid = DTB_GIC_PPI_BASE + prop_be32(p + 4);
    return true;
}

bool dtb_node_spi(u32 node, u32 gic, u32 *out_intid, bool *out_level) {
    if (!g_dtb.ready || !out_intid || !out_level) return false;
    const u8 *const p = node_interrupt(node, gic, 0);
    if (!p) return false;
    const u32 number = prop_be32(p + 4), flags = prop_be32(p + 8);
    if (prop_be32(p) != DTB_GIC_SPI_TYPE || number >= DTB_GIC_SPI_COUNT) return false;
    // What else the flags can hold names the CPUs of a private one.
    if (flags != DTB_IRQ_EDGE_RISING && flags != DTB_IRQ_LEVEL_HIGH) return false;
    *out_intid = DTB_GIC_SPI_BASE + number;
    *out_level = flags == DTB_IRQ_LEVEL_HIGH;
    return true;
}

bool dtb_pci_intx_route(u8 pci_dev, u8 pin, u32 *out_gic_intid) {
    if (!out_gic_intid) return false;

    const uint8_t *mask_d, *map_d;
    uint32_t mask_len, map_len;
    if (!dtb_get_compat_prop(DTB_PCI_COMPAT, "interrupt-map-mask",
                             &mask_d, &mask_len))
        return false;
    if (!dtb_get_compat_prop(DTB_PCI_COMPAT, "interrupt-map",
                             &map_d, &map_len))
        return false;

    // child_cells = #address-cells + #interrupt-cells of the PCI node,
    // which is exactly interrupt-map-mask's cell count.
    if (mask_len == 0 || (mask_len % 4) != 0) return false;
    uint32_t child_cells = mask_len / 4;
    if (child_cells < 1 || child_cells > DTB_PCI_CHILD_MAX) return false;

    if (map_len == 0 || (map_len % 4) != 0) return false;
    uint32_t total_cells = map_len / 4;
    if (total_cells < child_cells + 1 + DTB_GIC_INT_CELLS) return false;

    // Derive the per-row stride: the parent phandle (the first cell after
    // the child specifier) recurs at the head of every row's parent
    // specifier. The first clean recurrence that divides the table gives
    // the stride. Fallback: the documented QEMU-virt/ARM layout
    // (phandle + 2 parent-addr + 3 parent-int = 6 parent cells).
    uint32_t phandle = be32_load(map_d + (size_t)child_cells * 4);
    uint32_t stride = 0;
    if (phandle != 0) {
        for (uint32_t i = child_cells + 1; i < total_cells; i++) {
            if (be32_load(map_d + (size_t)i * 4) != phandle) continue;
            uint32_t s = i - child_cells;
            if (s >= child_cells + 1 + DTB_GIC_INT_CELLS &&
                (total_cells % s) == 0) {
                stride = s;
                break;
            }
        }
    }
    if (stride == 0) {
        stride = child_cells + 1u + 2u + DTB_GIC_INT_CELLS;   // = child + 6
        if ((total_cells % stride) != 0) return false;
    }

    // The masked child spec for (pci_dev, pin): phys.hi = dev << 11 (bus 0,
    // fn 0), phys.mid/lo = 0, and the trailing #interrupt-cells cell = pin.
    uint32_t want[DTB_PCI_CHILD_MAX];
    for (uint32_t j = 0; j < child_cells; j++) {
        uint32_t m = be32_load(mask_d + (size_t)j * 4);
        uint32_t cv;
        if (j == 0)                       cv = (uint32_t)pci_dev << 11;
        else if (j == child_cells - 1)    cv = (uint32_t)pin;
        else                              cv = 0;
        want[j] = cv & m;
    }

    uint32_t nrows = total_cells / stride;
    for (uint32_t r = 0; r < nrows; r++) {
        const uint8_t *row = map_d + (size_t)r * stride * 4;
        bool match = true;
        for (uint32_t j = 0; j < child_cells; j++) {
            uint32_t m  = be32_load(mask_d + (size_t)j * 4);
            uint32_t rv = be32_load(row + (size_t)j * 4) & m;
            if (rv != want[j]) { match = false; break; }
        }
        if (!match) continue;
        // Parent interrupt specifier = the last DTB_GIC_INT_CELLS cells of
        // the row: <type intid flags>. SPI type == 0; GIC INTID = 32 + intid.
        uint32_t itype = be32_load(row + (size_t)(stride - 3) * 4);
        uint32_t intid = be32_load(row + (size_t)(stride - 2) * 4);
        if (itype != DTB_GIC_SPI_TYPE) return false;
        if (intid > 1019u - DTB_GIC_SPI_BASE) return false;   // GIC INTID range
        *out_gic_intid = DTB_GIC_SPI_BASE + intid;
        return true;
    }
    return false;
}

// Of a PCI function's line 4 and 8 are read as a level, anything else as an edge.
#define DTB_IRQ_LEVEL_LOW    0x8u

// Reverse of dtb_pci_intx_route (F-A1 / I-15): given a GIC SPI INTID that
// resolves through the PCIe interrupt-map, report whether the DTB declares it
// LEVEL-triggered (virtio-PCI INTx) via the row's flags cell -- the cell
// dtb_pci_intx_route loads-adjacent but discards. Returns true + *out_level on a
// match; false if `intid` is not a PCI-INTx line in the map, in which case the
// caller keeps the edge default (the I-15-argued fallback; ARCH 9.3.1). Same
// interrupt-map walk + stride derivation as dtb_pci_intx_route, kept a separate
// self-contained query per this file's one-query-one-walk idiom.
bool dtb_pci_intid_is_level(u32 intid, bool *out_level) {
    if (!out_level) return false;

    const uint8_t *mask_d, *map_d;
    uint32_t mask_len, map_len;
    if (!dtb_get_compat_prop(DTB_PCI_COMPAT, "interrupt-map-mask",
                             &mask_d, &mask_len))
        return false;
    if (!dtb_get_compat_prop(DTB_PCI_COMPAT, "interrupt-map",
                             &map_d, &map_len))
        return false;

    if (mask_len == 0 || (mask_len % 4) != 0) return false;
    uint32_t child_cells = mask_len / 4;
    if (child_cells < 1 || child_cells > DTB_PCI_CHILD_MAX) return false;

    if (map_len == 0 || (map_len % 4) != 0) return false;
    uint32_t total_cells = map_len / 4;
    if (total_cells < child_cells + 1 + DTB_GIC_INT_CELLS) return false;

    // Per-row stride: identical derivation to dtb_pci_intx_route -- the first
    // clean recurrence of the parent phandle that divides the table, else the
    // documented QEMU-virt layout (child + phandle + 2 parent-addr + 3 int).
    uint32_t phandle = be32_load(map_d + (size_t)child_cells * 4);
    uint32_t stride = 0;
    if (phandle != 0) {
        for (uint32_t i = child_cells + 1; i < total_cells; i++) {
            if (be32_load(map_d + (size_t)i * 4) != phandle) continue;
            uint32_t s = i - child_cells;
            if (s >= child_cells + 1 + DTB_GIC_INT_CELLS &&
                (total_cells % s) == 0) {
                stride = s;
                break;
            }
        }
    }
    if (stride == 0) {
        stride = child_cells + 1u + 2u + DTB_GIC_INT_CELLS;
        if ((total_cells % stride) != 0) return false;
    }

    // Scan every row for the first GIC SPI whose resolved INTID matches. All
    // PCI INTx rows declare the same sense (level), so first-match is sound
    // even when several (dev,pin) rows swizzle to one shared line.
    uint32_t nrows = total_cells / stride;
    for (uint32_t r = 0; r < nrows; r++) {
        const uint8_t *row = map_d + (size_t)r * stride * 4;
        uint32_t itype = be32_load(row + (size_t)(stride - 3) * 4);
        uint32_t rid   = be32_load(row + (size_t)(stride - 2) * 4);
        uint32_t flags = be32_load(row + (size_t)(stride - 1) * 4);
        if (itype != DTB_GIC_SPI_TYPE) continue;
        if (rid > 1019u - DTB_GIC_SPI_BASE) continue;
        if (DTB_GIC_SPI_BASE + rid != intid) continue;
        uint32_t sense = flags & DTB_IRQ_SENSE_MASK;
        *out_level = (sense == DTB_IRQ_LEVEL_HIGH) || (sense == DTB_IRQ_LEVEL_LOW);
        return true;
    }
    return false;
}

// Shared walker for both MMIO windows. `want_space` is the phys.hi[25:24]
// code: 0b10 = 32-bit MMIO, 0b11 = 64-bit MMIO.
static bool dtb_pci_window_of(uint32_t want_space, u64 *out_base, u64 *out_size) {
    if (!out_base || !out_size) return false;
    const uint8_t *d;
    uint32_t len;
    if (!dtb_get_compat_prop(DTB_PCI_COMPAT, "ranges", &d, &len)) return false;

    // Each PCI `ranges` entry is 7 cells (28 bytes): child phys.hi/mid/lo
    // (3) + parent address (root #address-cells = 2) + size (2). phys.hi
    // bits [25:24] encode the space: 0b01 = I/O, 0b10 = 32-bit MMIO, 0b11
    // = 64-bit MMIO. Returns the window matching `want_space` (32-bit is
    // where virtio-pci BARs normally land on QEMU virt; the 64-bit one is
    // the only arena that can hold a multi-GiB BAR).
    const uint32_t ENTRY_CELLS = 7u;
    if (len == 0 || (len % 4) != 0) return false;
    uint32_t cells = len / 4;
    if (cells < ENTRY_CELLS) return false;
    uint32_t nentries = cells / ENTRY_CELLS;
    for (uint32_t e = 0; e < nentries; e++) {
        const uint8_t *ent = d + (size_t)e * ENTRY_CELLS * 4;
        uint32_t phys_hi = be32_load(ent);
        if (((phys_hi >> 24) & 0x3u) != want_space) continue;
        uint32_t p_hi = be32_load(ent + 12);
        uint32_t p_lo = be32_load(ent + 16);
        uint32_t s_hi = be32_load(ent + 20);
        uint32_t s_lo = be32_load(ent + 24);
        *out_base = ((u64)p_hi << 32) | p_lo;
        *out_size = ((u64)s_hi << 32) | s_lo;
        return true;
    }
    return false;
}

bool dtb_pci_mem_window(u64 *out_base, u64 *out_size) {
    return dtb_pci_window_of(0x2u, out_base, out_size);   // 32-bit MMIO
}

// The 64-bit (usually prefetchable) MMIO window. QEMU virt places it at
// 0x80_0000_0000 with 512 GiB of span -- the only arena that can hold a
// large BAR (a virtio-gpu `hostmem=4G` presents a 4 GiB BAR, which the
// ~752 MiB 32-bit window structurally cannot place; #166).
bool dtb_pci_mem_window64(u64 *out_base, u64 *out_size) {
    return dtb_pci_window_of(0x3u, out_base, out_size);
}

// Walk /chosen for a single property. Returns the property data bounds
// via *out_data / *out_len if found; returns false if the chosen node
// or named property is absent.
static bool dtb_chosen_prop(const char *prop, const uint8_t **out_data, uint32_t *out_len) {
    if (!g_dtb.ready) return false;
    struct dtb_node_entry e;
    for (u32 at = 0; dtb_node_iter(DTB_NODE_ROOT, &at, &e); )
        if (e.is_node && k_streq(e.name, "chosen") && node_prop(e.off, prop, out_data, out_len) == 1)
            return true;
    return false;
}

u64 dtb_get_chosen_kaslr_seed(void) {
    const uint8_t *data;
    uint32_t len;
    if (!dtb_chosen_prop("kaslr-seed", &data, &len)) return 0;
    // kaslr-seed is two u32 cells (8 bytes total). UEFI fills this
    // with hardware entropy on bare metal.
    if (len < 8) return 0;
    uint32_t hi = be32_load(data);
    uint32_t lo = be32_load(data + 4);
    return ((u64)hi << 32) | lo;
}

enum dtb_reg dtb_chosen_initrd(u64 *start, u64 *end) {
    if (!g_dtb.ready || !start || !end) return DTB_REG_BAD;
    struct dtb_node_entry e;
    bool pair = false;
    u64 from = 0, to = 0;
    for (u32 at = 0; dtb_node_iter(DTB_NODE_ROOT, &at, &e); ) {
        const u8 *a, *b; u32 alen, blen;
        if (!e.is_node || !k_streq(e.name, "chosen")) continue;
        const int starts = node_prop(e.off, "linux,initrd-start", &a, &alen);
        const int ends = node_prop(e.off, "linux,initrd-end", &b, &blen);
        if (starts == 0 && ends == 0) continue;
        if (pair || starts != 1 || ends != 1) return DTB_REG_BAD;
        if ((alen != 4 && alen != 8) || (blen != 4 && blen != 8)) return DTB_REG_BAD;
        from = prop_cells(a, alen / 4);
        to = prop_cells(b, blen / 4);
        pair = true;
    }
    if (from > to) return DTB_REG_BAD;
    if (from == to) return DTB_REG_NONE;
    *start = from;
    *end = to;
    return DTB_REG_OK;
}

u64 dtb_get_chosen_rng_seed(void) {
    const uint8_t *data;
    uint32_t len;
    if (!dtb_chosen_prop("rng-seed", &data, &len)) return 0;
    // /chosen/rng-seed is typically 32 bytes / 8 cells (QEMU virt
    // publishes 256 bits). XOR-fold all 4-byte cells into a single
    // u64 so the result preserves entropy across all bits regardless
    // of how many cells the bootloader provided. Alternate between
    // high and low halves to avoid trivial cancellation across
    // adjacent cells.
    u64 folded = 0;
    uint32_t i = 0;
    while (i + 4 <= len) {
        uint32_t cell = be32_load(data + i);
        u64 c = (u64)cell;
        if ((i / 4) & 1) {
            folded ^= c;
        } else {
            folded ^= (c << 32);
        }
        i += 4;
    }
    return folded;
}

// ---------------------------------------------------------------------------
// The seeds are wiped before the first program runs.
// ---------------------------------------------------------------------------
//
// The kernel's slide, its stack cookie and part of the CSPRNG's first key are
// computed from /chosen's seeds by published code, and /hw shows the tree to
// every program. So each property of these names, in any node, becomes
// FDT_NOPs -- header, length and value, as libfdt's fdt_nop_property does it --
// in the parser's copy and in the firmware's own blob, which stays in RAM.

static bool is_seed_name(const char *name) {
    return k_streq(name, "kaslr-seed") || k_streq(name, "rng-seed");
}

// `orig` is the firmware's blob, which is what the parser's copy was made from.
VISIBLE_IF_KERNEL_TESTS
void dtb_wipe_seeds_in(u8 *copy, u8 *orig) {
    struct fdt_walker w;
    walker_start(&w);
    for (;;) {
        const char *name = NULL;
        const uint8_t *data = NULL;
        uint32_t len = 0;
        const uint32_t tok = walker_next(&w, NULL, &name, &data, &len);
        if (tok == FDT_END) return;
        if (tok != FDT_PROP || !is_seed_name(name)) continue;
        const u32 from = (u32)(data - dtb_blob()) - FDT_PROP_HDR;
        for (u32 at = from; at < from + FDT_PROP_HDR + align4(len); at += 4) {
            *(volatile uint32_t *)(copy + at) = host_to_be32(FDT_NOP);
            *(volatile uint32_t *)(orig + at) = host_to_be32(FDT_NOP);
        }
    }
}

bool dtb_wipe_seeds(void) {
#ifdef THYLACINE_FAULT_TEST_seeds_left
    return false;               // nothing is wiped, and the boot must stop on the answer
#endif
    if (!g_dtb.ready || !g_dtb.copy) return false;
    dtb_wipe_seeds_in(g_dtb.copy, (u8 *)pa_to_kva(g_dtb.base));
    return true;
}

// ---------------------------------------------------------------------------
// CPU enumeration + PSCI method (P2-Ca).
// ---------------------------------------------------------------------------
//
// /cpus/cpu@N nodes are identified by device_type = "cpu". Each holds
// a `reg` property — under /cpus' #address-cells = 1 and #size-cells = 0
// (QEMU virt convention), `reg` is a single u32 cell holding the CPU's
// MPIDR aff bits.
//
// We don't track the parent — instead, we match by device_type =
// "cpu" globally. On QEMU virt this is unambiguous (only the 4 cpu@*
// nodes have device_type = "cpu"). On stranger boards a /cpus
// container check could be added; the trade-off is parser complexity
// vs precision. For v1.0 the global match suffices.

static u32 g_cpu_count_cached = 0;

// Walk callback: for each node with device_type = "cpu", report the
// cpu's reg cell (and, when present, its capacity-dmips-mhz). Stops
// recording past max_count but keeps counting.
//
// out_mpidrs: pre-allocated buffer of at least DTB_MAX_CPUS u64s.
// out_caps:   optional (NULL to ignore) buffer of at least DTB_MAX_CPUS
//             u32s; entry i = the cpu's raw capacity-dmips-mhz, or 0 if
//             the node did not declare it (capacity-dmips-mhz is a
//             positive value, so 0 is an unambiguous "absent" sentinel).
// returns: count actually populated (≤ DTB_MAX_CPUS).
static u32 dtb_walk_cpus(u64 *out_mpidrs, u32 *out_caps, u32 max_count) {
    if (!g_dtb.ready) return 0;

    struct fdt_walker w;
    walker_start(&w);

    // Per-node accumulator stack — track device_type, reg, capacity per node.
    struct {
        bool      is_cpu;
        u32       reg_cell;
        bool      reg_present;
        u32       cap_dmips;
    } stack[DTB_MAX_DEPTH];
    int sp = 0;
    u32 count = 0;

    for (;;) {
        const char *name = NULL, *propname = NULL;
        const uint8_t *propdata = NULL;
        uint32_t proplen = 0;
        uint32_t tok = walker_next(&w, &name, &propname, &propdata, &proplen);
        if (tok == FDT_END) break;

        if (tok == FDT_BEGIN_NODE) {
            if (sp < DTB_MAX_DEPTH) {
                stack[sp].is_cpu      = false;
                stack[sp].reg_cell    = 0;
                stack[sp].reg_present = false;
                stack[sp].cap_dmips   = 0;
            }
            sp++;
            continue;
        }
        if (tok == FDT_END_NODE) {
            if (sp > 0) {
                sp--;
                if (sp < DTB_MAX_DEPTH &&
                    stack[sp].is_cpu && stack[sp].reg_present) {
                    if (count < max_count) {
                        out_mpidrs[count] = (u64)stack[sp].reg_cell;
                        if (out_caps) out_caps[count] = stack[sp].cap_dmips;
                    }
                    count++;
                }
            }
            continue;
        }
        if (tok == FDT_PROP && sp > 0 && sp <= DTB_MAX_DEPTH) {
            int si = sp - 1;
            if (k_streq(propname, "device_type") &&
                proplen >= 4 &&
                stringlist_contains((const char *)propdata, proplen, "cpu")) {
                stack[si].is_cpu = true;
            } else if (k_streq(propname, "reg") && proplen >= 4) {
                // /cpus has #address-cells = 1; reg is a single u32 cell.
                stack[si].reg_cell    = be32_load(propdata);
                stack[si].reg_present = true;
            } else if (k_streq(propname, "capacity-dmips-mhz") && proplen >= 4) {
                // A single u32 cell — the per-core relative-performance hint
                // (ARCH §8.4.4). Absent on QEMU virt / homogeneous boards.
                stack[si].cap_dmips = be32_load(propdata);
            }
        }
    }
    return count;
}

u32 dtb_cpu_count(void) {
    if (g_cpu_count_cached) return g_cpu_count_cached;
    u64 ignore[DTB_MAX_CPUS];
    g_cpu_count_cached = dtb_walk_cpus(ignore, NULL, DTB_MAX_CPUS);
    return g_cpu_count_cached;
}

bool dtb_cpu_mpidr(u32 idx, u64 *out_mpidr) {
    if (!out_mpidr) return false;
    if (idx >= DTB_MAX_CPUS) return false;

    u64 ids[DTB_MAX_CPUS];
    u32 count = dtb_walk_cpus(ids, NULL, DTB_MAX_CPUS);
    if (idx >= count) return false;

    *out_mpidr = ids[idx];
    return true;
}

bool dtb_cpu_capacity(u32 idx, u32 *out_dmips_mhz) {
    if (!out_dmips_mhz) return false;
    if (idx >= DTB_MAX_CPUS) return false;

    u64 ids[DTB_MAX_CPUS];
    u32 caps[DTB_MAX_CPUS];
    u32 count = dtb_walk_cpus(ids, caps, DTB_MAX_CPUS);
    if (idx >= count) return false;
    if (caps[idx] == 0) return false;     // property absent on this node

    *out_dmips_mhz = caps[idx];
    return true;
}

dtb_psci_method_t dtb_psci_method(void) {
    if (!g_dtb.ready) return DTB_PSCI_NONE;

    struct fdt_walker w;
    walker_start(&w);

    bool in_psci = false;
    int psci_depth = -1;
    dtb_psci_method_t result = DTB_PSCI_NONE;

    for (;;) {
        const char *name = NULL, *propname = NULL;
        const uint8_t *propdata = NULL;
        uint32_t proplen = 0;
        uint32_t tok = walker_next(&w, &name, &propname, &propdata, &proplen);
        if (tok == FDT_END) break;

        if (tok == FDT_BEGIN_NODE) {
            // Match /psci or /psci@... — name starts with "psci".
            if (!in_psci && name[0] == 'p' && name[1] == 's' &&
                name[2] == 'c' && name[3] == 'i') {
                in_psci = true;
                psci_depth = w.depth;
            }
            continue;
        }
        if (tok == FDT_END_NODE) {
            if (in_psci && w.depth < psci_depth) break;
            continue;
        }
        if (tok == FDT_PROP && in_psci && k_streq(propname, "method")) {
            // method is a NUL-terminated string: "hvc" or "smc".
            if (proplen >= 4 && k_streq((const char *)propdata, "hvc")) {
                result = DTB_PSCI_HVC;
            } else if (proplen >= 4 && k_streq((const char *)propdata, "smc")) {
                result = DTB_PSCI_SMC;
            }
            break;
        }
    }
    return result;
}

// =============================================================================
// Tree-walk API (Menagerie devhw). The node tree exposed by structure-block
// offsets. See dtb.h for the contract. Every entry point bounds-checks its
// caller-supplied offset before forming a pointer, so a forged / stale offset
// is rejected rather than followed into arbitrary memory.
// =============================================================================

bool dtb_node_at(u32 node_off, const char **out_name, u32 *out_namelen) {
    if (!g_dtb.ready) return false;
    // Need the 4-byte token + at least the name's NUL within the block.
    if ((u64)node_off + 4 > g_dtb.size_struct) return false;

    const uint8_t *base = dtb_struct_base();
    if (be32_load(base + node_off) != FDT_BEGIN_NODE) return false;

    const char *nm  = (const char *)(base + node_off + 4);
    size_t maxn     = g_dtb.size_struct - (node_off + 4u);
    size_t l        = k_strnlen(nm, maxn);
    if (l >= maxn) return false;          // no NUL within bounds -> malformed

    if (out_name)    *out_name    = nm;
    if (out_namelen) *out_namelen = (u32)l;
    return true;
}

bool dtb_node_iter(u32 node_off, u32 *cursor, struct dtb_node_entry *out) {
    if (!g_dtb.ready || !cursor || !out) return false;

    const uint8_t *base = dtb_struct_base();

    struct fdt_walker w;
    w.end = base + g_dtb.size_struct;

    if (*cursor == 0) {
        // Fresh start: validate node_off, then position just past its
        // BEGIN_NODE token + (4-aligned) unit-name.
        const char *nm; u32 nl;
        if (!dtb_node_at(node_off, &nm, &nl)) return false;
        w.cur = base + node_off + 4 + align4(nl + 1u);
    } else {
        if ((u64)*cursor > g_dtb.size_struct) return false;
        w.cur = base + *cursor;
    }
    // depth is RELATIVE to the node body: 0 = a direct child / property of the
    // iterated node. A resumed cursor always points at a depth-0 entry, or at
    // the FDT_NOPs before one -- so an entry's offset is taken from the token
    // that was found, never from where the search for it began.
    w.depth = 0;

    const char *name = NULL, *propname = NULL;
    const uint8_t *propdata = NULL;
    uint32_t proplen = 0;
    uint32_t tok = walker_next(&w, &name, &propname, &propdata, &proplen);

    if (tok == FDT_PROP) {
        out->is_node = false;
        out->off     = (u32)(propdata - base) - FDT_PROP_HDR;
        out->name    = propname;
        out->namelen = (u32)k_strlen(propname);
        out->data    = propdata;
        out->datalen = proplen;
        *cursor = (u32)(w.cur - base);
        return true;
    }
    if (tok == FDT_BEGIN_NODE) {
        // A direct child. walker_next pushed depth to 1; skip its whole
        // subtree so the resume cursor lands on the next depth-0 entry. The
        // FDT_END break guards a malformed/truncated child against spinning.
        u32 child_off = (u32)((const uint8_t *)name - base) - 4u;
        const char *child_name = name;
        while (w.depth > 0) {
            if (walker_next(&w, NULL, NULL, NULL, NULL) == FDT_END) break;
        }
        out->is_node = true;
        out->off     = child_off;
        out->name    = child_name;
        out->namelen = (u32)k_strlen(child_name);
        out->data    = NULL;
        out->datalen = 0;
        *cursor = (u32)(w.cur - base);
        return true;
    }
    // FDT_END_NODE (closes the iterated node) or FDT_END (exhausted/malformed):
    // no more direct content. (FDT_NOP is consumed inside walker_next.)
    return false;
}

bool dtb_prop_at(u32 prop_off, const char **out_name,
                 const u8 **out_data, u32 *out_len) {
    if (!g_dtb.ready) return false;
    if ((u64)prop_off + FDT_PROP_HDR > g_dtb.size_struct) return false;

    const uint8_t *base = dtb_struct_base();
    const uint8_t *p = base + prop_off;
    if (be32_load(p) != FDT_PROP) return false;

    uint32_t len     = be32_load(p + 4);
    uint32_t nameoff = be32_load(p + 8);

    // Data must lie wholly within the structure block.
    if ((u64)prop_off + FDT_PROP_HDR + len > g_dtb.size_struct) return false;
    // Name offset must lie within the strings block, NUL-terminated there.
    if (nameoff >= g_dtb.size_strings) return false;
    const char *nm = dtb_strings_base() + nameoff;
    if (k_strnlen(nm, g_dtb.size_strings - nameoff) >= g_dtb.size_strings - nameoff)
        return false;

    if (out_name) *out_name = nm;
    if (out_data) *out_data = p + FDT_PROP_HDR;
    if (out_len)  *out_len  = len;
    return true;
}

bool dtb_node_parent(u32 node_off, u32 *out_parent_off) {
    if (!g_dtb.ready || !out_parent_off) return false;
    if (node_off == DTB_NODE_ROOT) { *out_parent_off = DTB_NODE_ROOT; return true; }

    const uint8_t *base = dtb_struct_base();

    struct fdt_walker w;
    walker_start(&w);

    // Stack of node offsets keyed by nesting depth (walker_next sets the root
    // at depth 1). When we reach the target node, its parent is the entry one
    // level up — or the root if the target is itself a depth-1 node.
    u32 stack[DTB_MAX_DEPTH];

    for (;;) {
        const char *name = NULL;
        uint32_t tok = walker_next(&w, &name, NULL, NULL, NULL);
        if (tok == FDT_END) break;
        if (tok != FDT_BEGIN_NODE) continue;

        int d = w.depth;                       // post-increment: root = 1
        u32 off = (u32)((const uint8_t *)name - base) - 4u;
        if (d >= 1 && d <= DTB_MAX_DEPTH) stack[d - 1] = off;
        if (off == node_off) {
            if (d <= 1) {
                *out_parent_off = DTB_NODE_ROOT;
            } else if (d - 2 < DTB_MAX_DEPTH) {
                *out_parent_off = stack[d - 2];
            } else {
                return false;                  // too deep to have tracked the parent
            }
            return true;
        }
    }
    return false;
}

VISIBLE_IF_KERNEL_TESTS
u32 dtb_bootargs_scan_count(const u8 *args, u32 len, const char *token) {
    if (!args || !token) return 0;
    size_t toklen = k_strlen(token);
    if (toklen == 0) return 0;
    // A complete whitespace-delimited word, never a substring: serial-sak=10
    // and another parameter's value must not answer serial-sak=1. A NUL ends
    // the string, whatever the property length says.
    u32 count = 0;
    for (u32 at = 0; at < len && args[at]; ) {
        while (at < len && (args[at] == ' ' || args[at] == '\t')) at++;
        u32 start = at;
        while (at < len && args[at] && args[at] != ' ' && args[at] != '\t') at++;
        if ((size_t)(at - start) == toklen) {
            size_t i = 0;
            while (i < toklen && args[start + i] == (u8)token[i]) i++;
            if (i == toklen) count++;
        }
    }
    return count;
}

#ifdef KERNEL_TESTS
bool dtb_bootargs_scan(const u8 *args, u32 len, const char *token) {
    return dtb_bootargs_scan_count(args, len, token) > 0;
}
#endif // KERNEL_TESTS

VISIBLE_IF_KERNEL_TESTS
u32 dtb_bootargs_count(const char *token) {
    static const char chosen[] = "chosen", bootargs[] = "bootargs";
    struct dtb_node_entry node, prop;
    u32 root_cursor = 0;
    while (dtb_node_iter(DTB_NODE_ROOT, &root_cursor, &node)) {
        if (!node.is_node || node.namelen != sizeof(chosen) - 1 || !k_streq(node.name, chosen))
            continue;
        u32 cursor = 0;
        while (dtb_node_iter(node.off, &cursor, &prop)) {
            if (prop.is_node || prop.namelen != sizeof(bootargs) - 1 || !k_streq(prop.name, bootargs))
                continue;
            return dtb_bootargs_scan_count(prop.data, prop.datalen, token);
        }
    }
    return 0;
}

bool dtb_bootargs_has_token(const char *token) {
    return dtb_bootargs_count(token) > 0;
}

// =============================================================================
// PCI MSI relationships. These readers do not change the immutable boot DTB.
// All arithmetic uses wide intermediates; malformed/ambiguous firmware fails
// closed so it cannot authorize a different controller or requester identity.
// =============================================================================
static bool msi_controller(u32 node, struct dtb_pci_msi *out) {
    struct dtb_pci_msi r = { .node = node };
    const u8 *p; u32 len, cells;
    if (dtb_node_compat(node, "arm,gic-v2m-frame")) r.kind = DTB_MSI_V2M;
    else if (dtb_node_compat(node, "arm,gic-v3-its")) r.kind = DTB_MSI_ITS;
    else return false;
    if (node_prop(node, "msi-controller", &p, &len) != 1 || len != 0 ||
        dtb_node_regs(node) != 1 || dtb_node_reg(node, 0, &r.pa, &r.size) != DTB_REG_OK ||
        r.pa >= (1ull << 40) || r.size > (1ull << 40) - r.pa) return false;
    if (r.kind == DTB_MSI_ITS &&
        (!node_u32(node, "#msi-cells", &cells) || cells != 1)) return false;
    int base = node_prop(node, "arm,msi-base-spi", &p, &len);
    if (base < 0) return false;
    if (base && (len != 4 || !node_u32(node, "arm,msi-base-spi", &r.spi_base))) return false;
    int count = node_prop(node, "arm,msi-num-spis", &p, &len);
    if (count < 0) return false;
    if (count && (len != 4 || !node_u32(node, "arm,msi-num-spis", &r.spi_count))) return false;
    if (base != count || (base && (r.kind != DTB_MSI_V2M || r.spi_base < 32 ||
        !r.spi_count || (u64)r.spi_base + r.spi_count > 1020))) return false;
    // One by one: as a whole, under -mstrict-align, it is a call to memcpy, which the
    // kernel does not have.
    out->pa = r.pa; out->size = r.size;
    out->kind = r.kind; out->node = r.node; out->device_id = r.device_id;
    out->spi_base = r.spi_base; out->spi_count = r.spi_count;
    return true;
}
bool dtb_msi_controller_n(u32 index, struct dtb_pci_msi *out) {
    if (!g_dtb.ready || !out) return false;
    struct fdt_walker w; walker_start(&w);
    for (;;) {
        // NOPs can precede a node: compute its offset from the returned name,
        // rather than from the cursor before walker_next skipped those NOPs.
        const char *name = NULL;
        u32 tok = walker_next(&w, &name, NULL, NULL, NULL);
        if (tok == FDT_END) return false;
        if (tok != FDT_BEGIN_NODE) continue;
        u32 node = (u32)((const u8 *)name - dtb_struct_base() - 4);
        if (index != 0) {
            struct dtb_pci_msi passed_over;
            if (msi_controller(node, &passed_over)) index--;
        } else if (msi_controller(node, out)) {
            return true;
        }
    }
}
VISIBLE_IF_KERNEL_TESTS
bool dtb_msi_map_decode(const u8 *data, u32 length, u32 mask, u16 rid,
                        u32 *phandle, u32 *device_id) {
    if (!data || !phandle || !device_id || !length || length % 16 || mask > 0xffffu)
        return false;
    u32 key = rid & mask, handle = 0, id = 0;
    bool found = false;
    for (u32 off = 0; off < length; off += 16) {
        u32 base = prop_be32(data + off), ph = prop_be32(data + off + 4);
        u32 target = prop_be32(data + off + 8), count = prop_be32(data + off + 12);
        if (!ph || ph == 0xffffffffu || !count || base > 0xffffu ||
            (u64)base + count > 0x10000ull || (u64)target + count > 0x100000000ull)
            return false;
        if (key >= base && key - base < count) {
            if (found) return false;
            found = true; handle = ph; id = target + key - base;
        }
    }
    if (!found) return false;
    *phandle = handle; *device_id = id; return true;
}
bool dtb_pci_msi_route(u16 requester_id, struct dtb_pci_msi *out) {
    if (!g_dtb.ready || !out) return false;
    // Enumeration currently supports one host bridge. Do not combine a map
    // from one bridge with a mask or parent from another matching node.
    struct fdt_walker hosts; walker_start(&hosts);
    u32 host = 0; bool have_host = false;
    for (;;) {
        const char *name = NULL;
        u32 tok = walker_next(&hosts, &name, NULL, NULL, NULL);
        if (tok == FDT_END) break;
        if (tok != FDT_BEGIN_NODE) continue;
        u32 node = (u32)((const u8 *)name - dtb_struct_base() - 4);
        const u8 *compat; u32 compat_len;
        if (node_prop(node, "compatible", &compat, &compat_len) < 0) return false;
        if (dtb_node_compat(node, DTB_PCI_COMPAT)) {
            if (have_host) return false;
            have_host = true; host = node;
        }
    }
    if (!have_host || !dtb_node_enabled(host)) return false;
    const u8 *data; u32 len, phandle = 0, device_id = 0;
    int map = node_prop(host, "msi-map", &data, &len);
    if (map < 0) return false;
    if (map) {
        const u8 *mask_data; u32 mask_len, mask = 0xffffu;
        int mask_present = node_prop(host, "msi-map-mask", &mask_data, &mask_len);
        if (mask_present < 0) return false;
        if (mask_present) {
            if (mask_len != 4) return false;
            mask = prop_be32(mask_data);
        }
        if (!dtb_msi_map_decode(data, len, mask, requester_id, &phandle, &device_id)) return false;
    } else {
        if (node_prop(host, "msi-parent", &data, &len) != 1 || len != 4)
            return false;
        phandle = prop_be32(data);
    }
    u32 target;
    if (!node_by_phandle(phandle, &target) || !dtb_node_enabled(target)) return false;
    // msi-parent alone carries no PCI sideband identity. ITS requires msi-map.
    if (!map && !dtb_node_compat(target, "arm,gic-v2m-frame")) return false;
    if (!msi_controller(target, out)) return false;
    out->device_id = device_id;
    return true;
}

// MSI frames in these bindings are direct children of their owning GIC.
// Compare the translated distributor address with the controller initialized
// by gic_init, rather than selecting the first MSI-compatible node in the tree.
bool dtb_msi_parent_matches(u32 controller_node, u64 distributor_pa) {
    u32 parent; u64 pa, size;
    if (!dtb_node_enabled(controller_node) ||
        !dtb_node_parent(controller_node, &parent) || parent == controller_node ||
        !dtb_node_enabled(parent) || !is_gic(parent) ||
        dtb_node_reg(parent, 0, &pa, &size) != DTB_REG_OK) return false;
    return pa == distributor_pa;
}
