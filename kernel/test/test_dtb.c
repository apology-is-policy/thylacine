// dtb.c leaf-API tests — DTB parser surface coverage.
//
// We can't trivially construct synthetic DTB blobs in the kernel
// environment without a host-side build (no malloc, no host runtime).
// Instead we exercise the parser against the LIVE boot DTB that
// `phys_init`'s caller already validated. Trees of other shapes are read on
// the host (tools/test-dtb-seeds.py, tools/test-pci-msi-dtb.py).

#include "test.h"
#include "../../arch/arm64/kaslr.h"
#include "../../arch/arm64/sections.h"

#include <thylacine/canary.h>
#include <thylacine/dtb.h>
#include <thylacine/page.h>
#include <thylacine/types.h>

// mix64 backwards, so that a test can ask for the very seed this boot was made
// from: a shift by 33 undoes itself, and an odd factor has an inverse.
static u64 odd_inverse(u64 a) {
    u64 x = a;
    for (int i = 0; i < 5; i++) x *= 2 - a * x;
    return x;
}

static u64 unmix64(u64 x) {
    x ^= x >> 33;
    x *= odd_inverse(0xC4CEB9FE1A85EC53ull);
    x ^= x >> 33;
    x *= odd_inverse(0xFF51AFD7ED558CCDull);
    x ^= x >> 33;
    return x;
}

static u32 be32_at(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

// Whether `seed` can be read out of `len` bytes in either form kaslr_init
// takes: eight bytes as they are, or the eight cells of an rng-seed folded.
static bool holds_seed(const u8 *p, u32 len, u64 seed) {
    for (u32 at = 0; at + 8 <= len; at += 4) {
        if ((((u64)be32_at(p + at) << 32) | be32_at(p + at + 4)) == seed) return true;
        if (at + 32 > len) continue;
        u64 folded = 0;
        for (u32 c = 0; c < 8; c++)
            folded ^= (u64)be32_at(p + at + 4 * c) << ((c & 1) ? 0 : 32);
        if (folded == seed) return true;
    }
    return false;
}

static bool names_a_seed(const char *name) {
    static const char *const seeds[] = { "kaslr-seed", "rng-seed" };
    for (u32 i = 0; i < 2; i++) {
        u32 k = 0;
        while (seeds[i][k] && name[k] == seeds[i][k]) k++;
        if (name[k] == seeds[i][k]) return true;
    }
    return false;
}

// The firmware's seeds are neither in the tree that /hw shows nor in the
// firmware's own blob (I-16).
void test_dtb_seeds_wiped(void) {
    TEST_ASSERT(dtb_is_ready(), "DTB parser should be initialized post-phys_init");

    kaslr_seed_source_t source = kaslr_get_seed_source();
    TEST_ASSERT(source == KASLR_SEED_DTB_KASLR_SEED || source == KASLR_SEED_DTB_RNG_SEED,
                "this machine's firmware gave a seed, or there is nothing to test");

    // The control: what is searched for below is this boot's seed.
    u64 seed  = unmix64(unmix64(canary_get_cookie()));
    u64 slide = kaslr_test_mix64(seed) & KASLR_OFFSET_MASK;
    if (slide == 0) slide = 1ull << KASLR_ALIGN_BITS;
    TEST_EXPECT_EQ(slide, kaslr_get_offset(), "the seed computed back from the cookie gives the slide");

    TEST_EXPECT_EQ(dtb_get_chosen_kaslr_seed(), 0ull, "no kaslr-seed is left to read");
    TEST_EXPECT_EQ(dtb_get_chosen_rng_seed(), 0ull, "no rng-seed is left to read");

    const u8 *blob = (const u8 *)pa_to_kva((paddr_t)_saved_dtb_ptr);
    u32 total = dtb_get_total_size();
    TEST_EXPECT_EQ(be32_at(blob), FDT_MAGIC, "the firmware's blob is where it was");
    TEST_ASSERT(total >= 0xC8, "DTB total_size should be reasonable");
    TEST_ASSERT(!holds_seed(blob, total, seed), "the firmware's blob holds the seed");

    // The parser's copy starts four bytes before the root's empty name.
    const char *root;
    TEST_ASSERT(dtb_node_at(DTB_NODE_ROOT, &root, NULL), "the root is a node");
    const u8 *copy = (const u8 *)root - 4;
    u32 off = be32_at(blob + 8), size = be32_at(blob + 36);
    TEST_ASSERT((u64)off + size <= total, "the structure block lies in the blob");
    TEST_ASSERT(!holds_seed(copy, size, seed), "the parser's copy holds the seed");

    u32 props = 0;
    bool named = false, same = true;
    for (u32 at = 0; at < size; at += 4) {
        const char *name;
        if (be32_at(copy + at) != be32_at(blob + off + at)) same = false;
        if (!dtb_prop_at(at, &name, NULL, NULL)) continue;
        props++;
        if (names_a_seed(name)) named = true;
    }
    TEST_ASSERT(props > 20, "the walk over the copy found the tree's properties");
    TEST_ASSERT(!named, "a property of the copy has a seed's name");
    TEST_ASSERT(same, "the copy and the firmware's blob say the same");
}

// pci-1a: the PCIe host bridge's INTx -> GIC INTID routing, parsed from
// the live boot DTB's interrupt-map. Device-independent (the routing
// table exists regardless of which PCI devices are plugged).
void test_dtb_pci_intx_route(void) {
    TEST_ASSERT(dtb_is_ready(), "DTB must be initialized post-phys_init");
    if (!test_board_has(test_on_virt(), "QEMU's own PCI bridge")) return;

    // QEMU virt's gpex routes INTx to GIC SPIs 3..6 (= INTID 35..38) by the
    // standard swizzle  INTID = 35 + (((dev % 4) + pin - 1) % 4).  The
    // interrupt-map-mask keeps only 2 device bits, so dev is taken mod 4 —
    // dev 4..7 alias dev 0..3, which exercises the mask path.
    for (u32 dev = 0; dev < 8; dev++) {
        for (u32 pin = 1; pin <= 4; pin++) {
            u32 intid = 0;
            bool ok = dtb_pci_intx_route((u8)dev, (u8)pin, &intid);
            TEST_ASSERT(ok, "dtb_pci_intx_route should resolve a valid (dev,pin)");
            u32 expect = 35u + (((dev % 4u) + pin - 1u) % 4u);
            TEST_EXPECT_EQ((u64)intid, (u64)expect,
                           "PCI INTx swizzle -> GIC INTID mismatch");
        }
    }

    // Invalid pins (0, 5) match no interrupt-map row -> false, *out untouched.
    u32 intid = 0xDEAD;
    TEST_ASSERT(!dtb_pci_intx_route(0, 0, &intid),
                "INTx pin 0 should not resolve");
    TEST_ASSERT(!dtb_pci_intx_route(0, 5, &intid),
                "INTx pin 5 should not resolve");
    TEST_EXPECT_EQ((u64)intid, (u64)0xDEADu,
                   "failed route must not write *out_gic_intid");
    // NULL out -> false.
    TEST_ASSERT(!dtb_pci_intx_route(0, 1, NULL),
                "NULL out_gic_intid should return false");
}

void test_dtb_pci_intid_is_level(void) {
    TEST_ASSERT(dtb_is_ready(), "DTB must be initialized post-phys_init");
    if (!test_board_has(test_on_virt(), "QEMU's own PCI bridge")) return;

    // F-A1 / I-15: QEMU virt declares the PCIe INTx lines (GIC INTID 35..38,
    // the full swizzle set from test_dtb_pci_intx_route) as LEVEL-triggered in
    // the interrupt-map flags cell. dtb_pci_intid_is_level must resolve each to
    // LEVEL -- the trigger kobj_irq_create derives + configures for a PCI line.
    for (u32 intid = 35; intid <= 38; intid++) {
        bool level = false;
        bool got = dtb_pci_intid_is_level(intid, &level);
        TEST_ASSERT(got, "PCI INTx INTID 35..38 found in the interrupt-map");
        TEST_ASSERT(level, "PCI INTx is LEVEL-triggered per the DTB flags cell");
    }

    // A non-PCI SPI (96, the irqfwd/irq-probe test line) is absent from the
    // interrupt-map -> false; kobj_irq_create then keeps the EDGE default (the
    // I-15-argued fallback, ARCH 9.3.1), leaving *out_level untouched.
    bool l = true;
    TEST_ASSERT(!dtb_pci_intid_is_level(96, &l),
                "a non-PCI SPI is not in the interrupt-map");
    TEST_EXPECT_EQ((u64)l, (u64)1u, "a failed lookup must not write *out_level");

    // NULL out -> false.
    TEST_ASSERT(!dtb_pci_intid_is_level(35, NULL),
                "NULL out_level should return false");
}

// pci-1a: the PCIe 32-bit MMIO window (the `ranges` entry the kernel
// assigns BARs from). QEMU virt: base 0x10000000, ~768 MiB.
void test_dtb_pci_mem_window(void) {
    TEST_ASSERT(dtb_is_ready(), "DTB must be initialized post-phys_init");
    if (!test_board_has(test_on_virt(), "QEMU's own PCI bridge")) return;

    u64 base = 0, size = 0;
    bool ok = dtb_pci_mem_window(&base, &size);
    TEST_ASSERT(ok, "dtb_pci_mem_window should find the 32-bit MMIO window");
    TEST_EXPECT_EQ(base, (u64)0x10000000ull,
                   "PCI MMIO window base should be 0x10000000 on QEMU virt");
    TEST_ASSERT(size >= 0x100000ull,
                "PCI MMIO window should be at least 1 MiB");
    TEST_ASSERT(base + size > base, "PCI MMIO window must not overflow");
    // NULL args -> false.
    TEST_ASSERT(!dtb_pci_mem_window(NULL, &size), "NULL base -> false");
}

// #166 / Warp-2 audit F3: the 64-bit MMIO window -- the arena a BAR too
// large for the ~752 MiB 32-bit window must come from (a `hostmem=N`
// virtio-gpu presents a multi-GiB one; without it the whole PCI claim
// aborts, which is what #166's userspace half could never fix alone).
//
// MEASURED PLATFORM FACT (both dumped with `-machine virt,dumpdtb`):
//   TCG  `-cpu cortex-a72` -> 3 ranges entries; the 0b11 window is
//                             0x80_0000_0000 + 512 GiB.
//   HVF  `-cpu host` (M2)  -> 2 entries ONLY (I/O + 32-bit MMIO). Apple
//                             Silicon's IPA limit makes QEMU omit the high
//                             window entirely.
// So presence is host-dependent and this test must not assert it. What it
// DOES assert unconditionally is the property a broken walker would break:
// a 0b11 query must never ALIAS the 32-bit entry. That is the bug worth
// catching -- a walker ignoring the space code returns true with the
// 32-bit window, which fails the `base >= 4 GiB` assert on TCG and the
// "must be absent, not aliased" assert on HVF.
void test_dtb_pci_mem_window64(void) {
    TEST_ASSERT(dtb_is_ready(), "DTB must be initialized post-phys_init");

    u64 b32 = 0, s32 = 0;
    if (!test_board_has(dtb_pci_mem_window(&b32, &s32), "a 32-bit PCI window")) return;
    TEST_ASSERT(s32 < 0x100000000ull,
                "the 32-bit window cannot hold a 4 GiB BAR (the #166 premise)");

    u64 base = 0, size = 0;
    if (dtb_pci_mem_window64(&base, &size)) {
        // Present (TCG): it must be a DISTINCT, high, large arena.
        TEST_ASSERT(base != b32, "the 64-bit window must not alias the 32-bit entry");
        TEST_ASSERT(base >= 0x100000000ull, "the 64-bit window lives above 4 GiB");
        TEST_ASSERT(size > s32, "the 64-bit window is the larger arena");
        TEST_ASSERT(base + size > base, "64-bit window must not overflow");
    } else {
        // Absent (HVF): the ONLY honest reading is "this host has no high
        // window", and a claim needing one fails honestly. Prove it was a
        // real absence rather than a parse failure -- the same property
        // read moments ago still works, and nothing was aliased into the
        // out-params.
        TEST_EXPECT_EQ(base, (u64)0, "absent window must not write out_base");
        TEST_EXPECT_EQ(size, (u64)0, "absent window must not write out_size");
        TEST_ASSERT(dtb_pci_mem_window(&b32, &s32),
                    "the ranges property is still parseable (absence is real)");
    }

    TEST_ASSERT(!dtb_pci_mem_window64(NULL, &size), "NULL base -> false");
}

static void msi_put32(u8 *p, u32 v) {
    p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8); p[3] = (u8)v;
}
void test_dtb_msi_map_bounds(void) {
    // Deliberately unaligned; the parser is a byte API, not a u32 array API.
    u8 storage[33] = {0}; u8 *map = storage + 1;
    msi_put32(map, 0x100); msi_put32(map + 4, 7);
    msi_put32(map + 8, 0x400); msi_put32(map + 12, 0x80);
    u32 ph = 99, id = 99;
    TEST_ASSERT(dtb_msi_map_decode(map, 16, 0x1ff, 0x1128, &ph, &id), "masked RID resolves");
    TEST_EXPECT_EQ(ph, 7u, "controller phandle");
    TEST_EXPECT_EQ(id, 0x428u, "translated DeviceID");
    TEST_ASSERT(!dtb_msi_map_decode(map, 16, 0xffff, 0x180, &ph, &id), "end exclusive");
    TEST_EXPECT_EQ(id, 0x428u, "failure leaves outputs unchanged");
    TEST_ASSERT(!dtb_msi_map_decode(map, 15, 0xffff, 0x128, &ph, &id), "partial tuple");
    TEST_ASSERT(!dtb_msi_map_decode(map, 16, 0x10000, 0x128, &ph, &id), "RID mask width");
    msi_put32(map + 12, 0x10000);
    TEST_ASSERT(!dtb_msi_map_decode(map, 16, 0xffff, 0x128, &ph, &id), "RID range overflow");
    msi_put32(map + 12, 0x80); msi_put32(map + 8, 0xfffffff0);
    TEST_ASSERT(!dtb_msi_map_decode(map, 16, 0xffff, 0x128, &ph, &id), "DeviceID overflow");
    msi_put32(map + 8, 0x400); msi_put32(map + 4, 0);
    TEST_ASSERT(!dtb_msi_map_decode(map, 16, 0xffff, 0x128, &ph, &id), "invalid phandle");
    msi_put32(map + 4, 7);
    for (u32 i = 0; i < 16; i++) map[16 + i] = map[i];
    TEST_ASSERT(!dtb_msi_map_decode(map, 32, 0xffff, 0x128, &ph, &id), "ambiguous routes");
    msi_put32(map + 16, 0x200); msi_put32(map + 28, 0);
    TEST_ASSERT(!dtb_msi_map_decode(map, 32, 0xffff, 0x128, &ph, &id), "malformed later row");
    msi_put32(map + 28, 0x80);
    TEST_ASSERT(dtb_msi_map_decode(map, 32, 0xffff, 0x128, &ph, &id), "disjoint routes");
}

void test_dtb_pci_msi_route(void) {
    struct dtb_pci_msi first, other;
    const u8 *data; u32 len;
    bool declared = dtb_get_compat_prop("pci-host-ecam-generic", "msi-map", &data, &len) ||
                    dtb_get_compat_prop("pci-host-ecam-generic", "msi-parent", &data, &len);
    if (!declared) {
        TEST_ASSERT(!dtb_pci_msi_route(0, &first), "MSI-unavailable host must not invent a route");
        return;
    }
    TEST_ASSERT(dtb_pci_msi_route(0x8, &first), "live QEMU PCI controller route");
    TEST_ASSERT(dtb_pci_msi_route(0x30, &other), "second requester route");
    TEST_EXPECT_EQ(first.node, other.node, "same controller node");
    TEST_EXPECT_EQ(first.pa, other.pa, "same translated register frame");
    TEST_ASSERT(first.pa && first.size >= 4096, "valid frame extent");
    if (first.kind == DTB_MSI_ITS) {
        TEST_EXPECT_EQ(first.device_id, 8u, "QEMU identity MSI map");
        TEST_EXPECT_EQ(other.device_id, 0x30u, "distinct ITS requester identity");
    } else TEST_EXPECT_EQ(first.kind, DTB_MSI_V2M, "supported controller kind");
}

// The launcher's bootargs declarations (the serial SAK posture, the virtio
// devices the kernel tests expect) are answered word by word. Each refusal has
// its acceptance one variable away, so a scan that matched nothing would fail.
static bool scan(const char *args, u32 len, const char *token) {
    return dtb_bootargs_scan((const u8 *)args, len, token);
}

void test_dtb_bootargs_whole_words(void) {
    static const char sak[] = "thylacine.serial-sak=1";
    static const char net[] = "thylacine.virtio-net";
    static const char line[] = "a thylacine.serial-sak=1\tthylacine.virtio-net b";
    const u32 n = sizeof(line) - 1;
    TEST_ASSERT(scan(line, n, sak), "a word between a space and a tab");
    TEST_ASSERT(scan(line, n, net), "a word between a tab and a space");
    TEST_ASSERT(scan(line, n, "a") && scan(line, n, "b"), "the first and the last word");

    static const char longer[] = "thylacine.serial-sak=10 thylacine.virtio-netx";
    TEST_ASSERT(!scan(longer, sizeof(longer) - 1, sak), "serial-sak=10 is not serial-sak=1");
    TEST_ASSERT(!scan(longer, sizeof(longer) - 1, net), "virtio-netx is not virtio-net");
    TEST_ASSERT(!scan(line, n, "thylacine.virtio-ne"), "a prefix of a word is not the word");
    static const char inside[] = "x=thylacine.serial-sak=1";
    TEST_ASSERT(!scan(inside, sizeof(inside) - 1, sak), "a word inside another parameter's value");
    TEST_ASSERT(scan(inside + 2, sizeof(inside) - 3, sak), "the same bytes as their own word");

    static const char nul[] = "a\0thylacine.virtio-net";
    TEST_ASSERT(!scan(nul, sizeof(nul) - 1, net), "a NUL ends the string within the length");
    TEST_ASSERT(scan(nul + 2, sizeof(nul) - 3, net), "the same word before any NUL");
    TEST_ASSERT(!scan(net, sizeof(net) - 2, net), "a word cut by the length is not the word");
    TEST_ASSERT(scan(net, sizeof(net) - 1, net), "the whole length holds the word");

    // One word per device instance: the count is every whole-word occurrence.
    static const char twice[] = "thylacine.virtio-blk x thylacine.virtio-blk thylacine.virtio-blkx";
    TEST_EXPECT_EQ(dtb_bootargs_scan_count((const u8 *)twice, sizeof(twice) - 1, "thylacine.virtio-blk"), 2u,
                   "two instances count two, and a longer word counts none");
    TEST_EXPECT_EQ(dtb_bootargs_scan_count((const u8 *)twice, sizeof(twice) - 1, "x"), 1u,
                   "a one-byte word between two others counts once");
    TEST_EXPECT_EQ(dtb_bootargs_scan_count((const u8 *)line, n, "thylacine.virtio-blk"), 0u,
                   "an absent word counts none");

    TEST_ASSERT(!scan(line, n, ""), "an empty token matches nothing");
    TEST_ASSERT(!scan(NULL, 4, net) && !scan(line, n, NULL), "absent arguments match nothing");
    TEST_ASSERT(!scan("   \t ", 5, net) && !scan(line, 0, "a"), "blank or empty bootargs match nothing");

    static const char ended[] = "x\nthylacine.serial-sak=1\r\n";
    TEST_ASSERT(scan(ended, sizeof(ended) - 1, sak), "the end of a line is no part of the word before it");
}

// A number on the command line, by the rule that joey reads it by.
void test_dtb_bootargs_number(void) {
    static const char name[] = "commit-interval=";
    static const struct { const char *line; bool is; u32 gives; } rows[] = {
        { "commit-interval=0", true, 0 }, { "commit-interval=00", true, 0 }, { "a commit-interval=5 b", true, 5 },
        { "a\tcommit-interval=86400\n", true, 86400 }, { "commit-interval=007", true, 7 },
        { "commit-interval=86401", false, 0 }, { "commit-interval=99999999999999999999", false, 0 },
        { "commit-interval=", false, 0 }, { "commit-interval= 0", false, 0 }, { "commit-interval=0x0", false, 0 },
        { "commit-interval=0,", false, 0 }, { "commit-interval=-1", false, 0 }, { "commit-interval=+0", false, 0 },
        { "commit-interval=0 commit-interval=0", false, 0 }, { "commit-interval=0 commit-interval=x", false, 0 },
        { "x.commit-interval=0", false, 0 }, { "x.commit-interval=9 commit-interval=0", true, 0 },
        { "commit-interval", false, 0 }, { "", false, 0 },
    };
    for (u32 i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        u32 len = 0, got = 77;
        while (rows[i].line[len]) len++;
        bool is = dtb_bootargs_scan_number((const u8 *)rows[i].line, len, name, 86401u, &got);
        TEST_ASSERT(is == rows[i].is, rows[i].line);
        TEST_EXPECT_EQ(got, is ? rows[i].gives : 77u, rows[i].line);
    }
}

void test_dtb_bootargs_word(void) {
    static const char name[] = "log-screen=";
    static const struct { const char *line; enum dtb_word is; } rows[] = {
        { "log-screen=firmware", DTB_WORD_IS }, { "a log-screen=firmware b", DTB_WORD_IS }, { "a\tlog-screen=firmware\n", DTB_WORD_IS },
        { "x.log-screen=off log-screen=firmware", DTB_WORD_IS },
        { "", DTB_WORD_NONE }, { "log-screen", DTB_WORD_NONE }, { "x.log-screen=firmware", DTB_WORD_NONE },
        { "a=log-screen=firmware", DTB_WORD_NONE },
        { "log-screen=", DTB_WORD_OTHER }, { "log-screen= firmware", DTB_WORD_OTHER }, { "log-screen=firmwar", DTB_WORD_OTHER },
        { "log-screen=firmwares", DTB_WORD_OTHER }, { "log-screen=firmware,", DTB_WORD_OTHER }, { "log-screen=off", DTB_WORD_OTHER },
        { "log-screen=Firmware", DTB_WORD_OTHER },
        { "log-screen=firmware log-screen=firmware", DTB_WORD_OTHER }, { "log-screen=firmware log-screen=off", DTB_WORD_OTHER },
        { "log-screen=off log-screen=firmware", DTB_WORD_OTHER }, { "log-screen=firmware log-screen=", DTB_WORD_OTHER },
    };
    for (u32 i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        u32 len = 0;
        while (rows[i].line[len]) len++;
        TEST_EXPECT_EQ(dtb_bootargs_scan_word((const u8 *)rows[i].line, len, name, "firmware"), rows[i].is, rows[i].line);
    }

    // The word's end against the end of what is read: one byte before it stands, at it the word may go on.
    static u8 line[4200];
    static const char word[] = "log-screen=firmware";
    const u32 wlen = sizeof(word) - 1u;
    for (u32 end = 4093u; end <= 4097u; end++) {
        for (u32 i = 0; i < sizeof(line); i++) line[i] = ' ';
        for (u32 i = 0; i < wlen; i++) line[end - wlen + i] = (u8)word[i];
        TEST_EXPECT_EQ(dtb_bootargs_scan_word(line, sizeof(line), name, "firmware"), end < 4095u ? DTB_WORD_IS : DTB_WORD_OTHER,
                       "a word at the end of what is read");
    }
}
