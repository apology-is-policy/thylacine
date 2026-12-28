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

// Internal cached state. Set by dtb_init(); read by all other entry points.
//
// P3-Bda: `relocated` is true after `dtb_relocate_to_buffer` has copied
// the DTB blob to a kernel direct-map buffer. When true, `struct_kva`
// and `strings_kva` are valid and dtb_struct_base / dtb_strings_base
// return them; when false, those helpers fall back to the original PA
// via TTBR0 identity.
static struct {
    bool ready;
    bool relocated;
    paddr_t base;
    const uint8_t *struct_kva;       // direct-map KVA of struct block (post-relocate)
    const char    *strings_kva;      // direct-map KVA of strings block (post-relocate)
    uint32_t totalsize;
    uint32_t off_struct;
    uint32_t off_strings;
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

// (be64_load was previously declared here as two be32_load calls. It was
// unused after switching dtb_get_memory and dtb_get_compat_reg to the
// shared read_reg_pair() helper, which inlines the four 4-byte loads
// directly. Removed at P1-C cleanup to silence -Wunused-function.)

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

bool dtb_init(paddr_t base) {
    g_dtb.ready = false;

    if (base == 0) {
        return false;
    }

    // P3-Bda: dtb_init runs at boot_main entry (pre-phys_init). It reads
    // the FDT header via TTBR0 identity (PA-as-VA at the original PA).
    // Direct-map reads at this point in boot empirically fail — likely
    // due to data-cache state inherited from pre-mmu-on (the cache was
    // off through build_page_tables; first MMU walks may hit stale
    // cache lines on some CPU implementations). The relocation step
    // (dtb_relocate_to_buffer, called from boot_main post-phys_init)
    // copies the blob to a buddy-allocated buffer; from then on,
    // dtb_struct_base / dtb_strings_base read through the direct-map
    // KVA of that buffer, and TTBR0 identity is no longer needed.
    const struct fdt_header_be *hdr = (const struct fdt_header_be *)(uintptr_t)base;

    uint32_t magic = be32_to_host(hdr->magic);
    if (magic != FDT_MAGIC) {
        return false;
    }

    uint32_t version = be32_to_host(hdr->version);
    uint32_t last_comp = be32_to_host(hdr->last_comp_version);
    // We support FDT spec v17 (current). last_comp_version <= 16 means the
    // DTB is backward-compatible with v16, which is what we parse.
    if (version < 17 || last_comp > 17) {
        return false;
    }

    g_dtb.base         = base;
    g_dtb.totalsize    = be32_to_host(hdr->totalsize);
    g_dtb.off_struct   = be32_to_host(hdr->off_dt_struct);
    g_dtb.off_strings  = be32_to_host(hdr->off_dt_strings);
    g_dtb.size_struct  = be32_to_host(hdr->size_dt_struct);
    g_dtb.size_strings = be32_to_host(hdr->size_dt_strings);
    g_dtb.ready        = true;

    return true;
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
//   2. g_dtb.struct_kva and g_dtb.strings_kva point into the buffer at
//      the appropriate offsets — direct-map KVAs (0xFFFF_0000_*).
//   3. g_dtb.relocated = true. dtb_struct_base / dtb_strings_base now
//      return the KVAs.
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
    if (g_dtb.relocated)  return true;          // idempotent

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

    // Switch the parser to read through the buffer.
    g_dtb.struct_kva  = buf_kva + g_dtb.off_struct;
    g_dtb.strings_kva = (const char *)buf_kva + g_dtb.off_strings;
    g_dtb.relocated   = true;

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
// We walk it with a simple loop. Callers express what they want via small
// callback-style helpers below (find compatible, get reg, etc.).
// ---------------------------------------------------------------------------

static const uint8_t *dtb_struct_base(void) {
    // P3-Bda: post-relocation use direct-map KVA into the kernel buffer;
    // pre-relocation fall back to TTBR0 identity at the original PA.
    if (g_dtb.relocated) return g_dtb.struct_kva;
    return (const uint8_t *)(uintptr_t)g_dtb.base + g_dtb.off_struct;
}

static const char *dtb_strings_base(void) {
    if (g_dtb.relocated) return g_dtb.strings_kva;
    return (const char *)(uintptr_t)g_dtb.base + g_dtb.off_strings;
}

// Align `n` up to a 4-byte boundary.
static inline uint32_t align4(uint32_t n) {
    return (n + 3u) & ~3u;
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
            if (w->cur + 8 > w->end) return 0;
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
            // Malformed DTB. Bail out with FDT_END to stop the walk.
            return FDT_END;
        }
    }
    return FDT_END;
}

// ---------------------------------------------------------------------------
// Memory and compatible-reg lookups.
// ---------------------------------------------------------------------------

// Read a (base, size) pair from a `reg` property. With #address-cells=2 and
// #size-cells=2 (QEMU virt convention), the property is 16 bytes: 4 cells
// × 4 bytes. We do four separate 4-byte loads rather than two 8-byte loads
// to keep accesses 4-byte-aligned (be64_load works similarly via two be32
// loads, but doing it explicitly here makes intent obvious and resists
// any future compiler change that might widen the access).
static void read_reg_pair(const uint8_t *propdata, uint64_t *base, uint64_t *size) {
    uint32_t b_hi = be32_load(propdata);
    uint32_t b_lo = be32_load(propdata + 4);
    uint32_t s_hi = be32_load(propdata + 8);
    uint32_t s_lo = be32_load(propdata + 12);
    *base = ((uint64_t)b_hi << 32) | b_lo;
    *size = ((uint64_t)s_hi << 32) | s_lo;
}

bool dtb_get_memory(u64 *base, u64 *size) {
    if (!g_dtb.ready) return false;

    struct fdt_walker w;
    walker_start(&w);

    bool in_memory = false;
    int memory_depth = -1;

    for (;;) {
        const char *name = NULL, *propname = NULL;
        const uint8_t *propdata = NULL;
        uint32_t proplen = 0;
        uint32_t tok = walker_next(&w, &name, &propname, &propdata, &proplen);
        if (tok == FDT_END) break;

        if (tok == FDT_BEGIN_NODE) {
            // Memory nodes are named "memory" or "memory@<addr>". Match
            // the unit-name form via a 7-byte prefix probe (the trailing
            // '@' is what distinguishes "memory" the prefix from a node
            // whose name happens to start with the letters 'memory' but
            // is something else — defensive even though no such node
            // exists in QEMU virt).
            bool is_memory = k_streq(name, "memory");
            if (!is_memory) {
                int i;
                static const char prefix[] = "memory@";
                for (i = 0; i < (int)sizeof(prefix) - 1; i++) {
                    if (name[i] != prefix[i]) break;
                }
                is_memory = (i == (int)sizeof(prefix) - 1);
            }
            if (!in_memory && is_memory) {
                in_memory = true;
                memory_depth = w.depth;
            }
            continue;
        }
        if (tok == FDT_END_NODE) {
            if (in_memory && w.depth < memory_depth) {
                in_memory = false;
            }
            continue;
        }
        if (tok == FDT_PROP && in_memory && k_streq(propname, "reg")) {
            // QEMU virt convention: #address-cells = 2, #size-cells = 2.
            // Each (base, size) entry is 4 cells = 16 bytes. Take the
            // first entry; multi-bank memory is post-v1.0.
            if (proplen < 16) return false;
            read_reg_pair(propdata, base, size);
            return true;
        }
    }
    return false;
}

// Maximum DTB node nesting depth supported. QEMU virt's tree is < 5 deep;
// 16 is a generous static cap. Exceeding it is malformed-DTB territory
// (or an attacker-controlled DTB; we'd panic, not silently corrupt).
#define DTB_MAX_DEPTH 16

bool dtb_get_compat_reg(const char *compat, u64 *base, u64 *size) {
    return dtb_get_compat_reg_n(compat, 0, base, size);
}

// Walk the structure block; for every node, track its compatible-match
// status and its reg property bounds (data + length). On END_NODE for a
// matched node, check whether reg has at least (idx+1) pairs and emit
// the requested pair.
//
// The reg property under #address-cells = 2, #size-cells = 2 (QEMU virt
// + ARM64 Linux convention) packs each (base, size) entry into 16
// bytes; we generalize over multi-region reg via the index argument.
// Per-call upper bound on idx. Real reg properties never have more
// than a handful of pairs; bound at 64 prevents `(idx + 1) * 16u`
// from overflowing u32 (which would make the bounds check below
// vacuously true and let the caller read past the property buffer).
#define DTB_REG_MAX_IDX   64u

bool dtb_get_compat_reg_n(const char *compat, u32 idx, u64 *base, u64 *size) {
    if (!g_dtb.ready) return false;
    if (idx > DTB_REG_MAX_IDX) return false;

    struct fdt_walker w;
    walker_start(&w);

    // Per-node accumulators in a stack indexed by nesting depth. Each
    // BEGIN_NODE pushes a fresh entry; each END_NODE pops and checks for
    // a complete match. The stack keeps parent-node state from being
    // clobbered when we descend into a child (the bug the previous
    // single-flag implementation had: PL011's compatible property
    // appears AFTER its reg property, so a flag set only on BEGIN/PROP
    // missed the match).
    struct {
        bool compat_matched;
        const uint8_t *reg_data;
        uint32_t reg_len;
    } stack[DTB_MAX_DEPTH];
    int sp = 0;

    for (;;) {
        const char *name = NULL, *propname = NULL;
        const uint8_t *propdata = NULL;
        uint32_t proplen = 0;
        uint32_t tok = walker_next(&w, &name, &propname, &propdata, &proplen);
        if (tok == FDT_END) break;

        if (tok == FDT_BEGIN_NODE) {
            if (sp < DTB_MAX_DEPTH) {
                stack[sp].compat_matched = false;
                stack[sp].reg_data = NULL;
                stack[sp].reg_len = 0;
            }
            sp++;
            continue;
        }
        if (tok == FDT_END_NODE) {
            if (sp > 0) {
                sp--;
                if (sp < DTB_MAX_DEPTH &&
                    stack[sp].compat_matched && stack[sp].reg_data) {
                    // Each (base, size) pair is 16 bytes. Bounds-check
                    // before indexing; reject malformed reg.
                    uint32_t need = (idx + 1) * 16u;
                    if (stack[sp].reg_len >= need) {
                        read_reg_pair(stack[sp].reg_data + idx * 16u,
                                      base, size);
                        return true;
                    }
                }
            }
            continue;
        }
        if (tok == FDT_PROP && sp > 0 && sp <= DTB_MAX_DEPTH) {
            int si = sp - 1;
            if (k_streq(propname, "compatible")) {
                if (stringlist_contains((const char *)propdata, proplen, compat)) {
                    stack[si].compat_matched = true;
                }
            } else if (k_streq(propname, "reg") && proplen >= 16) {
                stack[si].reg_data = propdata;
                stack[si].reg_len  = proplen;
            }
        }
    }
    return false;
}

// P4-F: enumerate every matching node, calling cb per match.
u32 dtb_for_each_compat_reg(const char *compat, dtb_compat_cb cb, void *arg) {
    if (!g_dtb.ready || !cb) return 0;

    struct fdt_walker w;
    walker_start(&w);

    struct {
        bool compat_matched;
        const uint8_t *reg_data;
        uint32_t reg_len;
    } stack[DTB_MAX_DEPTH];
    int sp = 0;
    u32 match_idx = 0;

    for (;;) {
        const char *name = NULL, *propname = NULL;
        const uint8_t *propdata = NULL;
        uint32_t proplen = 0;
        uint32_t tok = walker_next(&w, &name, &propname, &propdata, &proplen);
        if (tok == FDT_END) break;

        if (tok == FDT_BEGIN_NODE) {
            if (sp < DTB_MAX_DEPTH) {
                stack[sp].compat_matched = false;
                stack[sp].reg_data = NULL;
                stack[sp].reg_len = 0;
            }
            sp++;
            continue;
        }
        if (tok == FDT_END_NODE) {
            if (sp > 0) {
                sp--;
                if (sp < DTB_MAX_DEPTH &&
                    stack[sp].compat_matched && stack[sp].reg_data &&
                    stack[sp].reg_len >= 16) {
                    u64 base, size;
                    read_reg_pair(stack[sp].reg_data, &base, &size);
                    int rv = cb(match_idx, base, size, arg);
                    match_idx++;
                    if (rv != 0) return match_idx;
                }
            }
            continue;
        }
        if (tok == FDT_PROP && sp > 0 && sp <= DTB_MAX_DEPTH) {
            int si = sp - 1;
            if (k_streq(propname, "compatible")) {
                if (stringlist_contains((const char *)propdata, proplen, compat)) {
                    stack[si].compat_matched = true;
                }
            } else if (k_streq(propname, "reg") && proplen >= 16) {
                stack[si].reg_data = propdata;
                stack[si].reg_len  = proplen;
            }
        }
    }
    return match_idx;
}

bool dtb_has_compat(const char *compat) {
    if (!g_dtb.ready) return false;

    struct fdt_walker w;
    walker_start(&w);

    for (;;) {
        const char *name = NULL, *propname = NULL;
        const uint8_t *propdata = NULL;
        uint32_t proplen = 0;
        uint32_t tok = walker_next(&w, &name, &propname, &propdata, &proplen);
        if (tok == FDT_END) break;

        if (tok == FDT_PROP && k_streq(propname, "compatible")) {
            if (stringlist_contains((const char *)propdata, proplen, compat)) {
                return true;
            }
        }
    }
    return false;
}

// =============================================================================
// Generic named-property reader + PCI INTx routing / MMIO window (pci-1a).
// =============================================================================

VISIBLE_IF_KERNEL_TESTS
bool dtb_get_compat_prop(const char *compat, const char *prop,
                         const uint8_t **out_data, uint32_t *out_len) {
    if (!g_dtb.ready || !compat || !prop || !out_data || !out_len) return false;

    struct fdt_walker w;
    walker_start(&w);

    // Depth-stack mirror of dtb_get_compat_reg_n: per node, capture both
    // the compat match AND the target prop (the prop may precede
    // "compatible"); emit on END_NODE when both are present.
    struct {
        bool           compat_matched;
        const uint8_t *prop_data;
        uint32_t       prop_len;
        bool           prop_present;
    } stack[DTB_MAX_DEPTH];
    int sp = 0;

    for (;;) {
        const char *name = NULL, *propname = NULL;
        const uint8_t *propdata = NULL;
        uint32_t proplen = 0;
        uint32_t tok = walker_next(&w, &name, &propname, &propdata, &proplen);
        if (tok == FDT_END) break;

        if (tok == FDT_BEGIN_NODE) {
            if (sp < DTB_MAX_DEPTH) {
                stack[sp].compat_matched = false;
                stack[sp].prop_data = NULL;
                stack[sp].prop_len = 0;
                stack[sp].prop_present = false;
            }
            sp++;
            continue;
        }
        if (tok == FDT_END_NODE) {
            if (sp > 0) {
                sp--;
                if (sp < DTB_MAX_DEPTH &&
                    stack[sp].compat_matched && stack[sp].prop_present) {
                    *out_data = stack[sp].prop_data;
                    *out_len  = stack[sp].prop_len;
                    return true;
                }
            }
            continue;
        }
        if (tok == FDT_PROP && sp > 0 && sp <= DTB_MAX_DEPTH) {
            int si = sp - 1;
            if (k_streq(propname, "compatible")) {
                if (stringlist_contains((const char *)propdata, proplen, compat)) {
                    stack[si].compat_matched = true;
                }
            } else if (k_streq(propname, prop)) {
                stack[si].prop_data    = propdata;
                stack[si].prop_len     = proplen;
                stack[si].prop_present = true;
            }
        }
    }
    return false;
}

#define DTB_PCI_COMPAT       "pci-host-ecam-generic"
#define DTB_PCI_CHILD_MAX    8u      // sane cap on interrupt-map-mask cells
#define DTB_GIC_INT_CELLS    3u      // GIC <type intid flags> (universal)
#define DTB_GIC_SPI_TYPE     0u      // first interrupt cell: 0 = SPI
#define DTB_GIC_SPI_BASE     32u     // GIC INTID = 32 + SPI number
#define DTB_GIC_SPI_COUNT    988u    // INTIDs 32..1019
#define DTB_IRQ_LEVEL_MASK   0xcu    // flags: 1, 2 = an edge; 4, 8 = a level

bool dtb_get_compat_spi(const char *compat, u32 *out_intid, bool *out_level) {
    const uint8_t *d;
    uint32_t len;
    if (!out_intid || !out_level) return false;
    if (!dtb_get_compat_prop(compat, "interrupts", &d, &len)) return false;
    if (len < DTB_GIC_INT_CELLS * 4u) return false;
    uint32_t type = be32_load(d), number = be32_load(d + 4), flags = be32_load(d + 8);
    if (type != DTB_GIC_SPI_TYPE || number >= DTB_GIC_SPI_COUNT) return false;
    *out_intid = DTB_GIC_SPI_BASE + number;
    *out_level = (flags & DTB_IRQ_LEVEL_MASK) != 0u;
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

// The GIC DT interrupt-flags cell (the 3rd of `<type intid flags>`) low nibble
// encodes the trigger sense: 1 = edge-rising, 2 = edge-falling, 4 = level-high,
// 8 = level-low (Linux dt-bindings/interrupt-controller/irq.h). The GIC honours
// level-high + edge-rising; classify 4/8 as level, anything else as edge.
#define DTB_IRQ_SENSE_MASK   0xfu
#define DTB_IRQ_LEVEL_HIGH   0x4u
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

    struct fdt_walker w;
    walker_start(&w);

    bool in_chosen = false;
    int chosen_depth = -1;

    for (;;) {
        const char *name = NULL, *propname = NULL;
        const uint8_t *propdata = NULL;
        uint32_t proplen = 0;
        uint32_t tok = walker_next(&w, &name, &propname, &propdata, &proplen);
        if (tok == FDT_END) break;

        if (tok == FDT_BEGIN_NODE) {
            if (!in_chosen && k_streq(name, "chosen")) {
                in_chosen = true;
                chosen_depth = w.depth;
            }
            continue;
        }
        if (tok == FDT_END_NODE) {
            if (in_chosen && w.depth < chosen_depth) return false;
            continue;
        }
        if (tok == FDT_PROP && in_chosen && k_streq(propname, prop)) {
            *out_data = propdata;
            *out_len = proplen;
            return true;
        }
    }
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

// Helper for /chosen address values. QEMU virt with #address-cells=2
// emits 8-byte big-endian; some bootloaders use 4-byte. Accept either
// width; treat <4 bytes as absent.
static u64 dtb_chosen_addr_value(const uint8_t *data, uint32_t len) {
    if (len >= 8) {
        uint32_t hi = be32_load(data);
        uint32_t lo = be32_load(data + 4);
        return ((u64)hi << 32) | lo;
    }
    if (len >= 4) {
        return (u64)be32_load(data);
    }
    return 0;
}

bool dtb_get_chosen_initrd(u64 *start, u64 *end) {
    if (!start || !end) return false;
    const uint8_t *data;
    uint32_t len;

    if (!dtb_chosen_prop("linux,initrd-start", &data, &len)) return false;
    *start = dtb_chosen_addr_value(data, len);

    if (!dtb_chosen_prop("linux,initrd-end", &data, &len)) return false;
    *end = dtb_chosen_addr_value(data, len);

    // Sanity: end strictly greater than start; both non-zero.
    if (*start == 0 || *end <= *start) return false;
    return true;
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

// `copy` is the blob the parser reads, `orig` the firmware's own. True only when
// the whole tree was seen: the blocks lie in the blob and apart from each other,
// one root starts the structure block (DTB_NODE_ROOT is offset 0), every name ends
// and every value lies inside its block, and the end token is the block's last
// word. The parser's walker cannot say that -- it ends at a malformed token as it
// does at the end. Nothing outside the structure block is written.
VISIBLE_IF_KERNEL_TESTS
bool dtb_wipe_seeds_in(u8 *copy, u8 *orig) {
    if (!g_dtb.ready || !copy || !orig) return false;
    const u32 size = g_dtb.size_struct, nstrings = g_dtb.size_strings;
    const u64 tree = g_dtb.off_struct, names = g_dtb.off_strings;
    if (tree + size > g_dtb.totalsize || names + nstrings > g_dtb.totalsize) return false;
    if (tree < names + nstrings && names < tree + size) return false;
    if (((tree | size) & 3u) != 0) return false;

    copy += tree;
    orig += tree;
    const char *strings = (const char *)copy - tree + names;
    if (size == 0 || be32_load(copy) != FDT_BEGIN_NODE) return false;
    u32 depth = 0;
    for (u32 at = 0; size - at >= 4; ) {
        const u32 token = at;
        at += 4;
        switch (be32_load(copy + token)) {
        case FDT_NOP:
            continue;
        case FDT_END:
            return depth == 0 && at == size;
        case FDT_END_NODE:
            if (depth == 0) return false;
            depth--;
            continue;
        case FDT_BEGIN_NODE: {
            if (depth == 0 && token != 0) return false;
            size_t l = k_strnlen((const char *)copy + at, size - at);
            if (l == size - at) return false;
            at += align4((u32)l + 1u);          // size is a multiple of 4, so at <= size
            depth++;
            continue;
        }
        case FDT_PROP: {
            if (depth == 0 || size - at < 8) return false;
            const u32 len = be32_load(copy + at), nameoff = be32_load(copy + at + 4);
            at += 8;
            if (len > size - at) return false;
            at += align4(len);
            if (nameoff >= nstrings) return false;
            const char *name = strings + nameoff;
            if (k_strnlen(name, nstrings - nameoff) == nstrings - nameoff) return false;
            if (!is_seed_name(name)) continue;
            for (u32 w = token; w < at; w += 4) {
                *(volatile uint32_t *)(copy + w) = host_to_be32(FDT_NOP);
                *(volatile uint32_t *)(orig + w) = host_to_be32(FDT_NOP);
            }
            continue;
        }
        default:
            return false;
        }
    }
    return false;                               // the block ended before the tree did
}

bool dtb_wipe_seeds(void) {
    if (!g_dtb.relocated) return false;
#ifdef THYLACINE_FAULT_TEST_seeds_left
    // The tree has lost its end: the wipe must say so, and the boot must stop.
    *(volatile uint32_t *)(uintptr_t)(g_dtb.struct_kva + g_dtb.size_struct - 4) = host_to_be32(FDT_NOP);
#endif
    return dtb_wipe_seeds_in((u8 *)(uintptr_t)g_dtb.struct_kva - g_dtb.off_struct,
                             (u8 *)pa_to_kva(g_dtb.base));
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
static u32 msi_be32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}
// Tri-state: absent=0, present=1, malformed/duplicate=-1. Optional
// properties must not turn malformed firmware into a default value.
static int node_prop(u32 node, const char *name, const u8 **data, u32 *len) {
    u32 cursor = 0;
    struct dtb_node_entry e;
    bool found = false;
    while (dtb_node_iter(node, &cursor, &e)) {
        if (!e.is_node && k_streq(e.name, name)) {
            if (found) return -1; // duplicate property is not absence
            *data = e.data; *len = e.datalen; found = true;
        }
    }
    return found;
}
static bool node_u32(u32 node, const char *name, u32 *value) {
    const u8 *p; u32 len;
    if (node_prop(node, name, &p, &len) != 1 || len != 4) return false;
    *value = msi_be32(p); return true;
}
static bool node_compat(u32 node, const char *compat) {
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
static bool node_cells(u32 node, const char *name, u32 fallback, u32 *out) {
    const u8 *p; u32 len;
    *out = fallback;
    int present = node_prop(node, name, &p, &len);
    if (present < 0) return false;
    if (present) {
        if (len != 4) return false;
        *out = msi_be32(p);
    }
    return *out == 1 || *out == 2;
}
static u64 msi_cells(const u8 *p, u32 cells) {
    return cells == 1 ? msi_be32(p) : ((u64)msi_be32(p) << 32) | msi_be32(p + 4);
}
static bool node_reg_translated(u32 node, bool single, u64 *pa, u64 *size) {
    u32 bus, ac, sc, len;
    const u8 *p;
    if (!dtb_node_parent(node, &bus) || node == bus ||
        !node_cells(bus, "#address-cells", 2, &ac) ||
        !node_cells(bus, "#size-cells", 1, &sc) ||
        node_prop(node, "reg", &p, &len) != 1 || !len ||
        len % ((ac + sc) * 4) || (single && len != (ac + sc) * 4)) return false;
    u64 addr = msi_cells(p, ac), bytes = msi_cells(p + ac * 4, sc);
    if (!bytes || addr > ~0ull - bytes) return false;
    for (u32 depth = 0; bus != DTB_NODE_ROOT; depth++) {
        u32 parent, pac;
        if (depth >= DTB_MAX_DEPTH || !dtb_node_parent(bus, &parent) || parent == bus ||
            !node_cells(parent, "#address-cells", 2, &pac) ||
            node_prop(bus, "ranges", &p, &len) != 1) return false;
        if (len) {
            u32 stride = (ac + pac + sc) * 4;
            if (len % stride) return false;
            bool found = false; u64 translated = 0;
            for (u32 off = 0; off < len; off += stride) {
                u64 child = msi_cells(p + off, ac);
                u64 host = msi_cells(p + off + ac * 4, pac);
                u64 span = msi_cells(p + off + (ac + pac) * 4, sc);
                if (!span || child > ~0ull - span || host > ~0ull - span) return false;
                if (addr >= child && addr - child <= span && bytes <= span - (addr - child)) {
                    if (found) return false;
                    found = true; translated = host + (addr - child);
                }
            }
            if (!found) return false;
            addr = translated;
        }
        if (pac == 1 && (addr > 0xffffffffull || bytes > 0x100000000ull - addr)) return false;
        bus = parent; ac = pac;
        if (!node_cells(bus, "#size-cells", 1, &sc)) return false;
    }
    *pa = addr; *size = bytes; return true;
}
static bool msi_controller(u32 node, struct dtb_pci_msi *out) {
    struct dtb_pci_msi r = { .node = node };
    const u8 *p; u32 len, cells;
    if (node_compat(node, "arm,gic-v2m-frame")) r.kind = DTB_MSI_V2M;
    else if (node_compat(node, "arm,gic-v3-its")) r.kind = DTB_MSI_ITS;
    else return false;
    if (node_prop(node, "msi-controller", &p, &len) != 1 || len != 0 ||
        !node_reg_translated(node, true, &r.pa, &r.size) ||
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
    *out = r; return true;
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
        struct dtb_pci_msi r;
        if (msi_controller(node, &r) && index-- == 0) { *out = r; return true; }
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
        u32 base = msi_be32(data + off), ph = msi_be32(data + off + 4);
        u32 target = msi_be32(data + off + 8), count = msi_be32(data + off + 12);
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
static bool node_enabled(u32 node) {
    for (u32 depth = 0; depth < DTB_MAX_DEPTH; depth++) {
        const u8 *p; u32 len;
        int status = node_prop(node, "status", &p, &len);
        if (status < 0) return false;
        if (status &&
            !((len == 3 && p[0] == 'o' && p[1] == 'k' && p[2] == 0) ||
              (len == 5 && p[0] == 'o' && p[1] == 'k' && p[2] == 'a' && p[3] == 'y' && p[4] == 0)))
            return false;
        if (node == DTB_NODE_ROOT) return true;
        u32 parent;
        if (!dtb_node_parent(node, &parent) || parent == node) return false;
        node = parent;
    }
    return false;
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
        if (node_compat(node, DTB_PCI_COMPAT)) {
            if (have_host) return false;
            have_host = true; host = node;
        }
    }
    if (!have_host || !node_enabled(host)) return false;
    const u8 *data; u32 len, phandle = 0, device_id = 0;
    int map = node_prop(host, "msi-map", &data, &len);
    if (map < 0) return false;
    if (map) {
        const u8 *mask_data; u32 mask_len, mask = 0xffffu;
        int mask_present = node_prop(host, "msi-map-mask", &mask_data, &mask_len);
        if (mask_present < 0) return false;
        if (mask_present) {
            if (mask_len != 4) return false;
            mask = msi_be32(mask_data);
        }
        if (!dtb_msi_map_decode(data, len, mask, requester_id, &phandle, &device_id)) return false;
    } else {
        if (node_prop(host, "msi-parent", &data, &len) != 1 || len != 4)
            return false;
        phandle = msi_be32(data);
        if (!phandle || phandle == 0xffffffffu) return false;
    }
    struct fdt_walker w; walker_start(&w);
    bool found = false; u32 target = 0;
    for (;;) {
        const char *name = NULL;
        u32 tok = walker_next(&w, &name, NULL, NULL, NULL);
        if (tok == FDT_END) break;
        if (tok != FDT_BEGIN_NODE) continue;
        u32 node = (u32)((const u8 *)name - dtb_struct_base() - 4), value;
        const u8 *ph_data; u32 ph_len;
        int ph = node_prop(node, "phandle", &ph_data, &ph_len);
        if (ph < 0 || (ph && ph_len != 4)) return false;
        if (node_u32(node, "phandle", &value) && value == phandle) {
            if (found) return false;
            found = true; target = node;
        }
    }
    struct dtb_pci_msi r;
    if (!found || !node_enabled(target) || !msi_controller(target, &r)) return false;
    // msi-parent alone carries no PCI sideband identity. ITS requires msi-map.
    if (r.kind == DTB_MSI_ITS && !map) return false;
    r.device_id = device_id; *out = r; return true;
}

// MSI frames in these bindings are direct children of their owning GIC.
// Compare the translated distributor address with the controller initialized
// by gic_init, rather than selecting the first MSI-compatible node in the tree.
bool dtb_msi_parent_matches(u32 controller_node, u64 distributor_pa) {
    u32 parent; u64 pa, size;
    if (!node_enabled(controller_node) ||
        !dtb_node_parent(controller_node, &parent) || parent == controller_node ||
        !node_enabled(parent) ||
        !(node_compat(parent, "arm,gic-v3") || node_compat(parent, "arm,gic-400") ||
          node_compat(parent, "arm,cortex-a15-gic")) ||
        !node_reg_translated(parent, false, &pa, &size)) return false;
    return pa == distributor_pa;
}
