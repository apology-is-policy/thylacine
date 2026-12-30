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

static bool k_strneq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i]) return false;
    return true;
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

// An address on a bus. PCI's has a cell before it that says of what kind it is.
static u64 bus_address(const u8 *p, u32 cells) {
    return cells == 3 ? prop_cells(p + 4, 2) : prop_cells(p, cells);
}

// What a device asks for may go through PCI, whose addresses have three cells; a size has one or
// two everywhere.
static bool dma_widths(u32 ac, u32 sc) {
    return ac - 1u <= 2u && sc - 1u <= 1u;
}

// Where the CPU has the bytes [*at, *at + *size) of `bus`, whose widths are `ac` and `sc`: up
// through every bus above it. The tree is no deeper than DTB_MAX_DEPTH. With `dma` it is a
// device of that bus that goes there, `dma-ranges` say where it comes out, and what of it gets
// through every bus is the answer: NONE when that is nothing. `*cut` grows by what did not
// before it.
static enum dtb_reg seen_by_cpu(u32 bus, u32 ac, u32 sc, bool dma, u64 *size, u64 *at, u64 *cut) {
    u64 addr = *at, bytes = *size;
    if (!range_holds(addr, bytes)) return DTB_REG_BAD;
    while (bus != DTB_NODE_ROOT) {
        u32 parent, pac, psc, len; const u8 *p; bool usable;
        if (!dtb_node_parent(bus, &parent) || !bus_widths(parent, &pac, &psc, &usable))
            return DTB_REG_BAD;
        if (dma) usable = dma_widths(pac, psc);
        const int said = node_prop(bus, dma ? "dma-ranges" : "ranges", &p, &len);
        // A bus without `ranges` cannot be reached by the CPU, nor one behind a
        // parent whose addresses are no CPU addresses. What a device asks for goes through one
        // that says nothing of it as it is.
        if (!usable || said < 0 || (!said && !dma)) return DTB_REG_BAD;
        if (said && len != 0) {
            const u32 stride = (ac + pac + sc) * 4;
            if (len % stride) return DTB_REG_BAD;
            bool found = false; u64 host = 0, part = 0;
            for (u32 off = 0; off < len; off += stride) {
                const u64 child = bus_address(p + off, ac);
                const u64 there = bus_address(p + off + ac * 4, pac);
                const u64 span  = prop_cells(p + off + (ac + pac) * 4, sc);
                if (span == 0) continue;
                if (!range_holds(child, span) || !range_holds(there, span)) return DTB_REG_BAD;
                if (found || !meet(addr, addr + bytes, child, child + span)) continue;
                // The first window with a part of the tuple decides, as in Linux: a Raspberry
                // Pi 4 has narrow ones, and behind them one over all. A register block has to be in
                // it whole.
                const u64 before = addr < child ? child - addr : 0, from = addr + before - child;
                part = bytes - before < span - from ? bytes - before : span - from;
                if (part != bytes && !dma) return DTB_REG_BAD;
                found = true;
                *cut += before;
                host = there + from;
            }
            if (!found) return dma ? DTB_REG_NONE : DTB_REG_BAD;
            addr = host;
            bytes = part;
        } else if (!dma && (ac != pac || sc != psc)) {
            return DTB_REG_BAD;                 // identity between unlike widths says nothing
        }
        bus = parent; ac = pac; sc = psc;
    }
    *at = addr;
    *size = bytes;
    return DTB_REG_OK;
}

static enum dtb_reg reg_on(u32 node, u32 bus, u32 idx, u64 *pa, u64 *size) {
    u32 ac, sc; const u8 *p;
    const int tuples = reg_tuples(node, bus, &ac, &sc, &p);
    if (tuples < 0) return DTB_REG_BAD;
    if (idx >= (u32)tuples) return DTB_REG_NONE;
    p += (size_t)idx * (ac + sc) * 4;
    u64 addr = prop_cells(p, ac), cut = 0;
    u64 bytes = prop_cells(p + ac * 4, sc);
    if (bytes == 0) return DTB_REG_NONE;
    if (seen_by_cpu(bus, ac, sc, false, &bytes, &addr, &cut) != DTB_REG_OK) return DTB_REG_BAD;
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

bool dtb_next_dma_bus(u32 *bus) {
    while (dtb_next_node(bus)) {
        const u8 *p; u32 len;
        const int said = node_prop(*bus, "dma-ranges", &p, &len);
        if (said != 0 && (said < 0 || len != 0) && dtb_node_enabled(*bus)) return true;
    }
    return false;
}

enum dtb_reg dtb_dma_window(u32 bus, u32 idx, u64 *dev, u64 *pa, u64 *size) {
    if (!dev || !pa || !size) return DTB_REG_BAD;
    u32 parent, own[2], up[2], len; const u8 *p; bool usable;
    if (!dtb_node_parent(bus, &parent) || !bus_widths(bus, &own[0], &own[1], &usable) || !dma_widths(own[0], own[1])
        || !bus_widths(parent, &up[0], &up[1], &usable) || !dma_widths(up[0], up[1])
        || node_prop(bus, "dma-ranges", &p, &len) != 1)
        return DTB_REG_BAD;
    const u32 stride = (own[0] + up[0] + own[1]) * 4;
    if (len % stride) return DTB_REG_BAD;
    if (idx >= len / stride) return DTB_REG_NONE;
    p += (size_t)idx * stride;
    u64 from = bus_address(p, own[0]), cut = 0;
    p += own[0] * 4;
    u64 at = bus_address(p, up[0]), span = prop_cells(p + up[0] * 4, own[1]);
    if (!range_holds(from, span)) return DTB_REG_BAD;
    const enum dtb_reg r = span != 0 ? seen_by_cpu(parent, up[0], up[1], true, &span, &at, &cut) : DTB_REG_NONE;
    if (r == DTB_REG_BAD) return r;
    if (r == DTB_REG_NONE) span = 0;
    *dev = from + cut;
    *pa = at;
    *size = span;
    return DTB_REG_OK;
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

#ifdef KERNEL_TESTS
bool dtb_get_compat_prop(const char *compat, const char *prop,
                         const uint8_t **out_data, uint32_t *out_len) {
    if (!prop || !out_data || !out_len) return false;
    u32 node = DTB_NODE_NONE;
    while (next_enabled(compat, &node))
        if (node_prop(node, prop, out_data, out_len) == 1) return true;
    return false;
}
#endif

#define DTB_PCI_COMPAT       "pci-host-ecam-generic"
#define DTB_PCI_CHILD        4u      // cells of a function's line: three of its address, and the pin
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
#define DTB_IRQ_LEVEL_LOW    0x8u    // of a PCI function's line, a level like the other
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

// The one entry of `prop`: a provider, which counts what it has with `cells` cells, and these.
static bool provided(u32 node, const char *prop, const char *counts, u32 cells, u32 *provider, const u8 **which) {
    const u8 *p; u32 len, from, own;
    if (node_prop(node, prop, &p, &len) != 1 || len != 4u + cells * 4u) return false;
    if (!node_by_phandle(prop_be32(p), &from)) return false;
    if (!node_u32(from, counts, &own) || own != cells) return false;
    *provider = from;
    *which = p + 4;
    return true;
}

bool dtb_node_clock(u32 node, u32 *provider, u32 *which) {
    const u8 *number;
    if (!g_dtb.ready || !provider || !which || !provided(node, "clocks", "#clock-cells", 1, provider, &number)) return false;
    *which = prop_be32(number);
    return true;
}

bool dtb_node_mailbox(u32 node, u32 *mailbox) {
    const u8 *nothing;
    return g_dtb.ready && mailbox && provided(node, "mboxes", "#mbox-cells", 0, mailbox, &nothing);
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

// Whether a GIC can count its interrupts with so many cells: a type, a number and flags, and a
// GICv3 may have a fourth, for a private one that only some of the CPUs have.
static bool gic_cells(u32 gic, u32 cells) {
    return cells == DTB_GIC_INT_CELLS || (cells == DTB_GIC_INT_CELLS + 1u && dtb_node_compat(gic, "arm,gic-v3"));
}

// A node's own interrupts, one by one: its `interrupts-extended`, each of which names its
// controller, or else its `interrupts`, which all go to its parent's.
struct own_lines {
    const u8 *at, *end;
    u32 to, cells;      // where the last one goes, and with how many cells that one counts
    bool each;          // they name their controllers
    bool bad;           // one that cannot be read, and none behind it can be found
};

static void own_lines_of(u32 node, struct own_lines *l) {
    u32 len = 0;
    l->at = l->end = NULL;
    l->to = DTB_NODE_NONE;
    l->cells = 0;
    int has = node_prop(node, "interrupts-extended", &l->at, &len);
    l->each = has != 0;
    if (has == 0) has = node_prop(node, "interrupts", &l->at, &len);
    l->bad = has < 0;
    if (has != 1) l->at = NULL;
    else l->end = l->at + len;
    // Of a list that is not whole nobody knows where it is cut.
    if (l->at != l->end && !l->each)
        l->bad = !interrupt_parent(node, &l->to, &l->cells) || l->cells - 1u >= len / 4u || len % (l->cells * 4u) != 0;
}

// The next one: its cells, as its controller counts them.
static bool own_line_next(struct own_lines *l, const u8 **line) {
    if (l->bad || l->at == l->end) return false;
    l->bad = true;                      // until it is whole
    if (l->each) {
        if (l->end - l->at < 4) return false;
        const u32 handle = prop_be32(l->at);
        l->at += 4;
        l->to = DTB_NODE_NONE;          // an empty place in the list, with a handle of 0 and no more
        l->cells = 0;
        if (handle != 0 && (!node_by_phandle(handle, &l->to) || !node_u32(l->to, "#interrupt-cells", &l->cells))) return false;
    }
    if (l->cells > (u32)(l->end - l->at) / 4u) return false;
    *line = l->at;
    l->at += (size_t)l->cells * 4;
    l->bad = false;
    return true;
}

// The `idx`th of them, when it goes to that GIC: the cells of its type, its number and its flags.
static const u8 *node_interrupt(u32 node, u32 gic, u32 idx) {
    struct own_lines l;
    const u8 *p;
    own_lines_of(node, &l);
    do {
        if (!own_line_next(&l, &p)) return NULL;
    } while (idx-- != 0);
    if (l.to != gic || !gic_cells(gic, l.cells)) return NULL;
    return l.cells > DTB_GIC_INT_CELLS && prop_be32(p + 12) != 0 ? NULL : p;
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

// A node's `interrupt-map`, row by row: the cells of a child (its address on that bus, its pin),
// a controller, that one's own address cells (none when it does not say), and its interrupt.
struct line_map {
    const u8 *at, *end;
    const u8 *mask;                     // NULL: every bit of a child counts
    u32 child;                          // cells, of the mask too
    u32 handle, controller, up, cells;  // of the last row's controller
    bool bad;                           // a row that cannot be read, and none behind it can be found
};
#define DTB_MAP_CHILD_MAX 6u

// 1 when the node has one, 0 when not, -1 when what it has cannot be read.
static int line_map_of(u32 node, struct line_map *m) {
    u32 ac, ic, len, mask_len;
    const int has = node_prop(node, "interrupt-map", &m->at, &len);
    if (has != 1) return has;
    const int masked = node_prop(node, "interrupt-map-mask", &m->mask, &mask_len);
    if (masked < 0 || !node_u32(node, "#address-cells", &ac) || !node_u32(node, "#interrupt-cells", &ic)) return -1;
    if (ac > DTB_MAP_CHILD_MAX || ic == 0 || ic > DTB_MAP_CHILD_MAX - ac) return -1;
    m->child = ac + ic;
    m->end = m->at + len;
    m->handle = 0;
    m->bad = false;
    if (masked == 0) m->mask = NULL;
    return masked == 1 && mask_len != m->child * 4u ? -1 : 1;
}

// The next row that leads to a GIC which is on. *line: its type, its number and its flags.
static bool line_map_next(struct line_map *m, const u8 **child, const u8 **line) {
    while (!m->bad && m->at != m->end) {
        const u32 left = (u32)(m->end - m->at) / 4u;
        m->bad = true;                  // until the row is whole
        if (left < m->child + 1u) return false;
        const u32 handle = prop_be32(m->at + (size_t)m->child * 4);
        if (handle != m->handle || m->handle == 0) {
            const u8 *p; u32 len;
            if (!node_by_phandle(handle, &m->controller)) return false;
            const int has = node_prop(m->controller, "#address-cells", &p, &len);
            if (has < 0 || (has && len != 4) || !node_u32(m->controller, "#interrupt-cells", &m->cells)) return false;
            m->up = has ? prop_be32(p) : 0u;
            m->handle = handle;
        }
        const u32 before = m->child + 1u;
        if (m->up > left - before || m->cells > left - before - m->up) return false;
        const u8 *const row = m->at, *const own = row + (size_t)(before + m->up) * 4;
        m->at = own + (size_t)m->cells * 4;
        m->bad = false;
        if (!is_gic(m->controller) || !dtb_node_enabled(m->controller) || !gic_cells(m->controller, m->cells)) continue;
        if (m->cells > DTB_GIC_INT_CELLS && prop_be32(own + 12) != 0) continue;
        *child = row;
        *line = own;
        return true;
    }
    return false;
}

// The INTID of a shared line. False for a private one, and for a number that no GIC has.
static bool shared_line(const u8 *line, u32 *intid) {
    if (prop_be32(line) != DTB_GIC_SPI_TYPE || prop_be32(line + 4) >= DTB_GIC_SPI_COUNT) return false;
    *intid = DTB_GIC_SPI_BASE + prop_be32(line + 4);
    return true;
}

// The PCI host that the kernel drives, and the lines of its functions.
static bool pci_lines(struct line_map *m) {
    u32 host;
    return dtb_first_enabled(DTB_PCI_COMPAT, &host) && line_map_of(host, m) == 1 && m->child == DTB_PCI_CHILD;
}

bool dtb_pci_intx_route(u8 pci_dev, u8 pin, u32 *out_gic_intid) {
    struct line_map m;
    const u8 *child, *line;
    if (!out_gic_intid || !pci_lines(&m)) return false;
    // Bus 0, function 0; the two cells of the address in that function are 0.
    const u32 want[DTB_PCI_CHILD] = { (u32)pci_dev << 11, 0, 0, pin };
    while (line_map_next(&m, &child, &line)) {
        bool same = true;
        for (u32 i = 0; i < DTB_PCI_CHILD; i++)
            same = same && ((prop_be32(child + i * 4) ^ want[i]) & (m.mask ? prop_be32(m.mask + i * 4) : ~0u)) == 0;
        if (same) return shared_line(line, out_gic_intid);
    }
    return false;
}

bool dtb_pci_intid_is_level(u32 intid, bool *out_level) {
    struct line_map m;
    const u8 *child, *line;
    u32 its;
    if (!out_level || !pci_lines(&m)) return false;
    // All rows of a line say the same of it, for PCI's lines are levels; the first one does.
    while (line_map_next(&m, &child, &line)) {
        if (!shared_line(line, &its) || its != intid) continue;
        const u32 sense = prop_be32(line + 8) & DTB_IRQ_SENSE_MASK;
        *out_level = sense == DTB_IRQ_LEVEL_HIGH || sense == DTB_IRQ_LEVEL_LOW;
        return true;
    }
    return false;
}

// One that is named again has to be named alike.
static enum dtb_line line_and(enum dtb_line said, const u8 *line, u32 intid) {
    u32 its;
    if (!shared_line(line, &its) || its != intid) return said;
    const u32 flags = prop_be32(line + 8);
    const enum dtb_line now = flags == DTB_IRQ_LEVEL_HIGH ? DTB_LINE_LEVEL : flags == DTB_IRQ_EDGE_RISING ? DTB_LINE_EDGE : DTB_LINE_DISPUTED;
    return said == DTB_LINE_UNNAMED || said == now ? now : DTB_LINE_DISPUTED;
}

enum dtb_line dtb_line_of(u32 gic, u32 intid) {
    enum dtb_line said = DTB_LINE_UNNAMED;
    bool unread = false;
    u32 counts;
    if (!g_dtb.ready || intid < DTB_GIC_SPI_BASE) return said;
    if (gic == DTB_NODE_NONE || !node_u32(gic, "#interrupt-cells", &counts) || !gic_cells(gic, counts)) return DTB_LINE_UNREADABLE;
    // First of the nodes that are on. A line that none of them has can be that of one that is off, and
    // is wired as that one says: whoever turns the device on asks for it.
    for (u32 off = 0; off < 2u && said == DTB_LINE_UNNAMED; off++)
        for (u32 node = DTB_NODE_NONE; dtb_next_node(&node); ) {
            const u8 *p, *child; u32 len;
            struct own_lines own;
            struct line_map m;
            const int leads = line_map_of(node, &m);
            if (leads == 0 && node_prop(node, "interrupts", &p, &len) == 0 && node_prop(node, "interrupts-extended", &p, &len) == 0) continue;
            if (dtb_node_enabled(node) == (off != 0)) continue;
            own_lines_of(node, &own);
            while (own_line_next(&own, &p))
                if (own.to == gic) said = line_and(said, p, intid);
            // Those of the devices behind a bridge, which the bridge's node has.
            while (leads == 1 && line_map_next(&m, &child, &p))
                if (m.controller == gic) said = line_and(said, p, intid);
            if (own.bad || leads < 0 || (leads == 1 && m.bad)) unread = true;
        }
    return said == DTB_LINE_UNNAMED && unread ? DTB_LINE_UNREADABLE : said;
}

// One of the PCI host's windows: `space` is what bits 25 and 24 of an entry's first cell say, 2 for
// memory with 32 bits of address, 3 for one with 64. An entry has the three cells of PCI's address,
// the host's parent's cells, and two of length.
static bool pci_window(u32 space, u64 *out_base, u64 *out_size) {
    u32 host, bus, cells, ac, sc, len; const u8 *p; bool usable;
    if (!out_base || !out_size || !dtb_first_enabled(DTB_PCI_COMPAT, &host)) return false;
    if (!node_u32(host, "#address-cells", &cells) || cells != 3 || !node_u32(host, "#size-cells", &cells) || cells != 2) return false;
    if (!dtb_node_parent(host, &bus) || bus == host || !bus_widths(bus, &ac, &sc, &usable) || !usable) return false;
    if (node_prop(host, "ranges", &p, &len) != 1 || len % ((3 + ac + 2) * 4) != 0) return false;
    for (const u8 *const end = p + len; p != end; p += (size_t)(3 + ac + 2) * 4) {
        if (((prop_be32(p) >> 24) & 3u) != space) continue;
        const u64 there = prop_cells(p + 4, 2);
        u64 base = prop_cells(p + 12, ac), size = prop_cells(p + (size_t)(3 + ac) * 4, 2), cut = 0;
        // A BAR gets the address that the CPU uses, so the two have to be one.
        if (size == 0 || seen_by_cpu(bus, ac, sc, false, &size, &base, &cut) != DTB_REG_OK || base != there) return false;
        *out_base = base;
        *out_size = size;
        return true;
    }
    return false;
}

bool dtb_pci_mem_window(u64 *out_base, u64 *out_size) { return pci_window(2u, out_base, out_size); }

// QEMU's virt has it at 0x80_0000_0000, 512 GiB of it: a virtio-gpu with hostmem=4G has a BAR
// of 4 GiB, for which the other one has no room (#166).
bool dtb_pci_mem_window64(u64 *out_base, u64 *out_size) { return pci_window(3u, out_base, out_size); }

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
// The CPUs, and the PSCI method.
// ---------------------------------------------------------------------------

#define CPU_NUMBER_BITS 0xff00ffffffull     // the affinity fields of MPIDR_EL1

static struct dtb_cpu g_cpus[DTB_MAX_CPUS];
static u32 g_cpu_count;                     // of all, those past the table as well
static bool g_cpus_known;

static struct dtb_cpu cpu_of(u32 bus, u32 node) {
    struct dtb_cpu cpu = { .mpidr = DTB_CPU_NO_NUMBER };
    const u8 *p; u32 len, ac, sc; bool usable;
    if (bus_widths(bus, &ac, &sc, &usable) && (ac == 1 || ac == 2) && sc == 0 &&
        node_prop(node, "reg", &p, &len) == 1 && len == ac * 4 && (prop_cells(p, ac) & ~CPU_NUMBER_BITS) == 0)
        cpu.mpidr = prop_cells(p, ac);
    (void)node_u32(node, "capacity-dmips-mhz", &cpu.capacity);
    const int method = node_prop(node, "enable-method", &p, &len);
    if (method == 0) return cpu;
    cpu.start = DTB_CPU_OTHER;
    if (method == 1 && prop_says(p, len, "psci")) {
        cpu.start = DTB_CPU_PSCI;
    } else if (method == 1 && prop_says(p, len, "spin-table") &&
               node_prop(node, "cpu-release-addr", &p, &len) == 1 && len == 8 && (prop_cells(p, 2) & 7u) == 0) {
        cpu.start = DTB_CPU_SPIN;
        cpu.release = prop_cells(p, 2);
    }
    return cpu;
}

static void read_cpus(void) {
    if (g_cpus_known || !g_dtb.ready) return;
    u32 top = 0, at, held = 0;
    struct dtb_node_entry cpus, e;
    while (dtb_node_iter(DTB_NODE_ROOT, &top, &cpus)) {
        if (!cpus.is_node || !k_streq(cpus.name, "cpus")) continue;
        for (at = 0; dtb_node_iter(cpus.off, &at, &e); ) {
            const u8 *p; u32 len;
            if (!e.is_node || !dtb_node_enabled(e.off) || node_prop(e.off, "device_type", &p, &len) != 1 ||
                !prop_says(p, len, "cpu")) continue;
            const struct dtb_cpu cpu = cpu_of(cpus.off, e.off);
            g_cpu_count++;
            u32 i = held < DTB_MAX_CPUS ? held++ : DTB_MAX_CPUS;
            for (; i > 0 && g_cpus[i - 1].mpidr > cpu.mpidr; i--)
                if (i < DTB_MAX_CPUS) g_cpus[i] = g_cpus[i - 1];
            if (i < DTB_MAX_CPUS) g_cpus[i] = cpu;
        }
    }
    g_cpus_known = true;
}

u32 dtb_cpu_count(void) {
    read_cpus();
    return g_cpu_count;
}

bool dtb_cpu(u32 idx, struct dtb_cpu *cpu) {
    read_cpus();
    if (!cpu || idx >= DTB_MAX_CPUS || idx >= g_cpu_count) return false;
    *cpu = g_cpus[idx];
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

// What stands between two words of the command line. joey and the Warden read the same line: all of them must see the
// same words.
static bool bootargs_blank(u8 c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == 0;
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
        while (at < len && args[at] && bootargs_blank(args[at])) at++;
        u32 start = at;
        while (at < len && !bootargs_blank(args[at])) at++;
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

// joey reads no more of the line than this (g_bootargs in usr/joey/joey.c).
#define BOOTARGS_READ 4095u

// How many words of the first `len` bytes begin with `name`, and where the last one goes on behind it.
static u32 bootargs_named(const u8 *args, u32 len, const char *name, u32 *at) {
    size_t namelen = k_strlen(name);
    u32 words = 0;
    for (u32 i = 0; namelen != 0 && i + namelen <= len; i++) {
        if (i > 0 && !bootargs_blank(args[i - 1])) continue;
        size_t j = 0;
        while (j < namelen && args[i + j] == (u8)name[j]) j++;
        if (j == namelen) { words++; *at = i + (u32)namelen; }
    }
    return words;
}

VISIBLE_IF_KERNEL_TESTS
enum dtb_word dtb_bootargs_scan_word(const u8 *args, u32 len, const char *name, const char *value) {
    if (!args || !name || !value) return DTB_WORD_NONE;
    if (len > BOOTARGS_READ) len = BOOTARGS_READ;
    u32 at = 0, words = bootargs_named(args, len, name, &at);
    if (words == 0) return DTB_WORD_NONE;
    if (words != 1) return DTB_WORD_OTHER;
    for (; *value; value++, at++)
        if (at >= len || args[at] != (u8)*value) return DTB_WORD_OTHER;
    if (at == BOOTARGS_READ) return DTB_WORD_OTHER;        // the end of the read may have cut the word
    return at == len || bootargs_blank(args[at]) ? DTB_WORD_IS : DTB_WORD_OTHER;
}

VISIBLE_IF_KERNEL_TESTS
bool dtb_bootargs_scan_number(const u8 *args, u32 len, const char *name, u32 limit, u32 *out) {
    if (!args || !name || !out) return false;
    if (len > BOOTARGS_READ) len = BOOTARGS_READ;
    u32 at = 0;
    if (bootargs_named(args, len, name, &at) != 1) return false;   // of two that differ neither is the right one
    u64 v = 0;
    u32 digits = 0;
    for (; at < len && args[at] >= '0' && args[at] <= '9'; at++, digits++) {
        v = v * 10u + (u64)(args[at] - '0');
        if (v >= limit) return false;
    }
    if (digits == 0 || at == BOOTARGS_READ) return false;  // the end of the read may have cut the number
    if (at < len && !bootargs_blank(args[at])) return false;
    *out = (u32)v;
    return true;
}

static bool dtb_bootargs(const u8 **args, u32 *len) {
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
            *args = prop.data;
            *len = prop.datalen;
            return true;
        }
    }
    return false;
}

VISIBLE_IF_KERNEL_TESTS
u32 dtb_bootargs_count(const char *token) {
    const u8 *args;
    u32 len;
    return dtb_bootargs(&args, &len) ? dtb_bootargs_scan_count(args, len, token) : 0;
}

bool dtb_bootargs_has_token(const char *token) {
    return dtb_bootargs_count(token) > 0;
}

enum dtb_word dtb_bootargs_word(const char *name, const char *value) {
    const u8 *args;
    u32 len;
    return dtb_bootargs(&args, &len) ? dtb_bootargs_scan_word(args, len, name, value) : DTB_WORD_NONE;
}

bool dtb_bootargs_number(const char *name, u32 limit, u32 *out) {
    const u8 *args;
    u32 len;
    return dtb_bootargs(&args, &len) && dtb_bootargs_scan_number(args, len, name, limit, out);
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
