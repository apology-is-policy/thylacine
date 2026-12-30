// FDT (Flattened Device Tree) parser — minimal hand-rolled.
//
// Per ARCHITECTURE.md §22.2: hardware discovery is via DTB. This parser
// reads the DTB QEMU loaded into RAM and lets the kernel ask:
//
//   - dtb_init(base)             validate magic + cache header
//   - dtb_next_memory(&m)        the banks of memory
//   - dtb_get_compat_reg(...)    find first node matching compatible
//                                string; return its first reg range
//   - dtb_get_chosen_kaslr_seed  extract /chosen/kaslr-seed (P1-C)
//
// All FDT fields on the wire are big-endian; we read on a little-endian
// ARM64 host, so every multi-byte field gets byte-swapped.
//
// Specification: devicetree-specification.readthedocs.io v0.4
// (mirrors Linux's Documentation/devicetree/booting-without-of.txt).

#ifndef THYLACINE_DTB_H
#define THYLACINE_DTB_H

#include <thylacine/types.h>

// FDT magic in HOST byte order. The on-disk value is big-endian
// 0xd00dfeed; our reader byte-swaps before comparing.
#define FDT_MAGIC      0xd00dfeedu

// Structure-block tokens (big-endian on disk; we compare after byte-swap).
#define FDT_BEGIN_NODE 0x00000001u
#define FDT_END_NODE   0x00000002u
#define FDT_PROP       0x00000003u
#define FDT_NOP        0x00000004u
#define FDT_END        0x00000009u

// An FDT_PROP token with its length and its name offset: the value follows.
#define FDT_PROP_HDR   12u

// Pin the FDT format constants at compile time (P1-I audit F35). A
// merge-conflict typo on FDT_MAGIC would silently reject every DTB on
// boot; static_asserts catch the drift before the kernel ships.
_Static_assert(FDT_MAGIC == 0xd00dfeedu,
               "FDT_MAGIC must be 0xd00dfeed per Devicetree Specification v0.4");
_Static_assert(FDT_BEGIN_NODE == 1 && FDT_END_NODE == 2 &&
               FDT_PROP == 3 && FDT_NOP == 4 && FDT_END == 9,
               "FDT_* token values pinned to spec");

// Initialize the parser. `base` is the physical address of the DTB
// (received in x0 by start.S; stored in _saved_dtb_ptr).
//
// Returns true on success (magic valid, header readable). On failure
// (NULL base, magic mismatch, version unsupported), returns false and
// the parser is not usable.
//
// Re-entrant against itself only in the trivial sense: re-calling with
// the same base re-validates and is idempotent. Calling with a different
// base re-points the parser; subsequent calls operate on the new DTB.
bool dtb_init(paddr_t base);

// Why dtb_init answered as it did. A stop before there is a console has only this
// to say, so the values are kept.
enum dtb_health {
    DTB_SOUND     = 0,
    DTB_ABSENT    = 1,   // no address was handed over
    DTB_MISPLACED = 2,   // not on eight bytes
    DTB_NOT_A_TREE = 3,  // the magic number is not there
    DTB_VERSION   = 4,
    DTB_BLOCKS    = 5,   // a block leaves the blob, meets another or is not aligned
    DTB_RESERVES  = 6,   // the reserve table does not end
    DTB_STRUCTURE = 7,   // the structure block is not one whole tree
};
enum dtb_health dtb_health(void);

// The most that Linux's boot protocol for arm64 lets a tree be.
#define DTB_SIZE_MAX (2u << 20)

// Whether dtb_init() previously succeeded.
bool dtb_is_ready(void);

// Total size in bytes of the DTB blob (= the FDT header's totalsize
// field). Used by phys_init to reserve the DTB region from the
// physical allocator. Returns 0 if dtb_init has not run.
u32 dtb_get_total_size(void);

// P3-Bda: relocate the DTB blob from the original PA (where QEMU placed
// it) to a kernel-allocated buffer. After this call, all DTB walks
// (dtb_struct_base / dtb_strings_base internally) read through the
// buffer's kernel direct-map KVA instead of via TTBR0 identity at the
// original PA. Once relocated, retiring TTBR0 identity is safe (no
// DTB code path touches the original PA anymore).
//
// Must be called AFTER phys_init (the buffer comes from buddy via
// kpage_alloc). Idempotent: re-calling is a no-op once g_dtb.relocated
// is true.
//
// Returns true on success. Returns false on:
//   - dtb_init not run yet (g_dtb.ready == false).
//   - kpage_alloc OOM (insufficient buddy memory at boot — typical
//     v1.0 DTB is ~1 KiB, which always fits).
bool dtb_relocate_to_buffer(void);

// The registers of a node, as the CPU sees them: the widths come from the parent
// (2 and 1 when it gives none) and the address goes up through every `ranges`.
// This is the one place in the kernel that turns a `reg` into an address.
enum dtb_reg {
    DTB_REG_OK,
    DTB_REG_NONE,   // no such tuple, an empty one, or no CPU address (PCI, a CPU, I2C)
    DTB_REG_BAD,    // it is there and contradicts itself, or the CPU cannot reach it
};
enum dtb_reg dtb_node_reg(u32 node, u32 idx, u64 *pa, u64 *size);
// How many tuples `reg` holds, empty ones too; 0 without one; -1 when malformed.
int dtb_node_regs(u32 node);

// The nodes in the tree's order. Start with DTB_NODE_NONE; false at the end.
#define DTB_NODE_NONE 0xffffffffu
bool dtb_next_node(u32 *node);
// Those of a kind, disabled ones too.
bool dtb_next_compat(const char *compat, u32 *node);
bool dtb_node_compat(u32 node, const char *compat);     // whether it is of this kind
bool dtb_first_enabled(const char *compat, u32 *node);  // the one that the kernel takes
// What `status` says of a node and all its parents. Use only what is on; what keeps us
// away from something is void only when it is off.
enum dtb_state {
    DTB_STATE_ON,       // each has none, or "okay"
    DTB_STATE_OFF,      // one of them says "disabled"
    DTB_STATE_OTHER,    // "reserved", "fail", a word nobody knows, or two of them
};
enum dtb_state dtb_node_state(u32 node);
bool dtb_node_enabled(u32 node);        // it is on

// The memory that devices reach by themselves. A bus that says in `dma-ranges` that its devices
// do not see all of it as the CPU does is limited; one without the property, or with an empty
// one, is not. The next limited one that is on: start with DTB_NODE_NONE, false after the last.
bool dtb_next_dma_bus(u32 *bus);
// The idx'th piece of the CPU's addresses that they reach: what the buses above let through of
// it, PCI's among them, and in *dev by which address they have its first byte. One of which nothing is left is
// OK, with *size 0. NONE behind the last. BAD: the bus or one above it contradicts itself.
enum dtb_reg dtb_dma_window(u32 bus, u32 idx, u64 *dev, u64 *pa, u64 *size);

// The node that firmware's `stdout-path` names, by a path from the root or by an alias,
// whatever stands behind a colon. NONE: it names none. BAD: it names what is not there, or
// not one node alone.
enum dtb_reg dtb_stdout(u32 *node);

// The banks of memory, one by one, over all nodes with device_type "memory" at the root and
// all their tuples, empty ones passed over: start with .node = DTB_NODE_NONE and hand the
// same record back. NONE is the end; after BAD there is no next.
struct dtb_memory {
    u32 node;
    u64 pa, size;
    bool ours;          // the node is on. The RAM of one that is not is somebody else's,
                        // and still no place for a device
    u32 at, tuple;      // the reader's own
};
enum dtb_reg dtb_next_memory(struct dtb_memory *m);

// The header's table of reserved memory, entry by entry. Start with 0; NONE is the end.
enum dtb_reg dtb_next_memreserve(u32 *next, u64 *pa, u64 *size);

// The children of /reserved-memory that are not off, in the same way. One without
// registers (dtb_node_regs == 0) names no place: it asks a system to find one.
struct dtb_reserved {
    u32 node;
    const char *name;
    bool placed;        // it has a `reg`, whether or not that can be read
    bool nomap;
    bool reusable;
    u32 parent, top, at;    // the reader's own
};
bool dtb_next_reserved(struct dtb_reserved *r);

// The word that starts a CPU which waits in firmware's code (`cpu-release-addr`), node
// after node, those of disabled CPUs too. Start with DTB_NODE_NONE; NONE is the end.
enum dtb_reg dtb_next_release(u32 *node, u64 *pa);

// Find the first node whose "compatible" property contains `compat`,
// then return its first `reg` (base, size) pair.
//
// Used by P1-B to discover the PL011 base address (compat = "arm,pl011")
// and by P1-G to find the GIC distributor, ARM generic timer, etc.
//
// Returns true on success.
bool dtb_get_compat_reg(const char *compat, u64 *base, u64 *size);

// Like dtb_get_compat_reg, but returns the `reg` pair at `idx` (0-based)
// within the matched node's reg property. GICv3 uses a two-region reg
// (distributor at idx 0, redistributor at idx 1); GICv2 uses two regions
// (distributor at idx 0, CPU interface at idx 1) too. A single-region
// reg (e.g. PL011) is reachable with idx = 0 — equivalent to
// dtb_get_compat_reg.
//
// Returns false if no node matches `compat`, or if the matched node's
// reg property holds fewer than (idx + 1) pairs.
bool dtb_get_compat_reg_n(const char *compat, u32 idx,
                          u64 *base, u64 *size);

// True iff some DTB node's "compatible" property contains `compat`.
// Used by gic.c for v2-vs-v3 autodetect (probe "arm,gic-v3" first, then
// "arm,cortex-a15-gic" / "arm,gic-400" for v2). Cheaper than the full
// dtb_get_compat_reg walk if you only care whether a string exists.
bool dtb_has_compat(const char *compat);

// P4-F: enumerate every node whose `compatible` contains `compat`.
// Calls `cb(match_idx, reg_base, reg_size, arg)` per matching node
// using the node's first reg pair. The match_idx is 0-based in DTB
// declaration order. Iteration stops if the callback returns non-zero
// or the DTB is exhausted. Returns the number of matches dispatched.
//
// Used by virtio.c to enumerate the 32 virtio-mmio slots QEMU virt
// publishes; future drivers needing multi-match enumeration follow
// the same pattern.
typedef int (*dtb_compat_cb)(u32 match_idx, u64 reg_base, u64 reg_size, void *arg);
u32 dtb_for_each_compat_reg(const char *compat, dtb_compat_cb cb, void *arg);

#ifdef KERNEL_TESTS
// Read a named property's raw bytes from the FIRST node whose "compatible"
// contains `compat`. Returns the property data pointer + length via
// *out_data / *out_len (pointing into the DTB blob, valid for the kernel's
// lifetime). Returns false if no matching node has the property. Like
// dtb_get_compat_reg_n it tolerates "compatible" appearing after the target
// property within the node (depth-stack walk). (pci-1a.)
bool dtb_get_compat_prop(const char *compat, const char *prop,
                         const u8 **out_data, u32 *out_len);
#endif // KERNEL_TESTS

// The one clock of a node: the node that gives it, and which of that node's it is. False if it
// names none or several, or if the provider counts them with anything but one cell.
bool dtb_node_clock(u32 node, u32 *provider, u32 *which);
// The one mailbox of a node, by `mboxes`. False likewise; it counts with no cell.
bool dtb_node_mailbox(u32 node, u32 *mailbox);

// The GIC INTID of the first interrupt of a node, and whether its line is level-triggered.
// False if it names none that can be read, if the line goes to another controller than `gic`,
// the node of the one that the kernel drives, or if it is not an SPI (I-15: nothing is
// assumed in its place).
// Ask it of the node that the registers are from: the next one of its kind is another device.
bool dtb_node_spi(u32 node, u32 gic, u32 *out_intid, bool *out_level);

// What the whole tree says of a shared line of the GIC `gic`: every node, by its `interrupts` or
// its `interrupts-extended`, and every row of an `interrupt-map`. The nodes that are off are
// asked when none that is on names it.
enum dtb_line {
    DTB_LINE_UNNAMED,   // nobody names it
    DTB_LINE_EDGE,
    DTB_LINE_LEVEL,
    DTB_LINE_DISPUTED,  // two say otherwise, or one says what no shared line can be
    DTB_LINE_UNREADABLE, // nobody names it that can be read, and there is one that cannot
};
enum dtb_line dtb_line_of(u32 gic, u32 intid);

// The INTID of the virtual timer, an interrupt that each CPU has for itself. Its line is a
// level by the architecture, whatever the tree's flags say. False as above.
bool dtb_timer_ppi(u32 gic, u32 *out_intid);

// PCI INTx -> GIC INTID routing (pci-1a, the virtio-PCI transport).
//
// Parse the PCIe host bridge's `interrupt-map` (compatible =
// "pci-host-ecam-generic") to resolve the GIC INTID a device at PCI
// device-number `pci_dev` (bus 0, function 0) raises on legacy INTx pin
// `pin` (1 = INTA .. 4 = INTD). Each row is as long as the two nodes say: the host's
// #address-cells and #interrupt-cells, and those of the controller that it names.
//
// Returns true + *out_gic_intid (an ABSOLUTE GIC SPI INTID, >= 32) on a
// clean SPI match; false if the node/property is absent or malformed, the
// matched entry is not a GIC SPI, or no row matches (pin out of range).
bool dtb_pci_intx_route(u8 pci_dev, u8 pin, u32 *out_gic_intid);

// Reverse of dtb_pci_intx_route (F-A1 / I-15): given a GIC SPI `intid` that
// resolves through the PCIe `interrupt-map`, report whether the DTB declares
// it LEVEL-triggered (the flags cell the forward function discards). virtio-PCI
// legacy INTx is level; virtio-mmio is edge. Returns true + *out_level on a
// match; false if `intid` is not a PCI-INTx line in the map.
bool dtb_pci_intid_is_level(u32 intid, bool *out_level);

// PCIe 32-bit non-prefetchable MMIO window (pci-1a) -- the CPU-PA range
// from the host bridge's `ranges`, through every bus above it, from which the kernel assigns BARs (we
// boot bare, so no UEFI/firmware assigns them). Returns true + *out_base /
// *out_size (on QEMU virt: 0x10000000 / ~768 MiB); false if the node or
// `ranges` is absent or has no 32-bit-MMIO entry, or if a device behind the bridge sees the
// window at another address than the CPU.
bool dtb_pci_mem_window(u64 *out_base, u64 *out_size);

// The 64-bit MMIO window (phys.hi[25:24] == 0b11), where a BAR too large
// for the 32-bit window is placed (#166: a hostmem-enabled virtio-gpu
// presents a multi-GiB BAR).
bool dtb_pci_mem_window64(u64 *out_base, u64 *out_size);

// Read /chosen/kaslr-seed as 64 bits (the property is two u32 cells in
// the DTB; we concatenate them in the FDT-cell order). Returns 0 if the
// node or property is absent.
//
// UEFI on bare metal (Pi 5) populates /chosen/kaslr-seed. QEMU's direct
// -kernel boot DOES NOT — it only publishes /chosen/rng-seed. Use
// dtb_get_chosen_rng_seed() as the second-tier fallback.
//
// Used by arch/arm64/kaslr.c.
u64 dtb_get_chosen_kaslr_seed(void);

// Read /chosen/rng-seed as 64 bits, XOR-folding all 4-byte cells. The
// property is typically 32 bytes / 8 cells (256 bits) on QEMU virt and
// most UEFI environments; we collapse to 64 bits while preserving
// entropy across all cells via alternating high/low XOR.
//
// Returns 0 if /chosen or the rng-seed property is absent.
//
// Used by arch/arm64/kaslr.c as the second-tier seed source after
// /chosen/kaslr-seed.
u64 dtb_get_chosen_rng_seed(void);

// Turn every kaslr-seed and rng-seed property of the tree into FDT_NOPs, in the
// parser's copy and in the firmware's blob. Both getters above answer 0 from
// then on, and /hw shows no such file. Called once by boot_main after the
// seeds' last reader and before the first program, for the kernel's slide and
// its stack cookie follow from them by published code (I-16). False when the
// blob is not relocated yet: the caller must not let a program run then.
bool dtb_wipe_seeds(void);
#ifdef KERNEL_TESTS
// The same over two given blobs with the header dtb_init read
// (tools/test-dtb-seeds.py).
void dtb_wipe_seeds_in(u8 *copy, u8 *orig);
#endif // KERNEL_TESTS

// Where the loader put the initial file system: /chosen's linux,initrd-start and
// linux,initrd-end, each of one or two cells. NONE without them or when it is empty; BAD
// when one is missing, is there twice or has another length, when two nodes have a pair,
// or when it ends before it starts.
enum dtb_reg dtb_chosen_initrd(u64 *start, u64 *end);

// The CPUs that are on, under /cpus, in the order of their numbers, whatever the order in
// the tree. The table is read once.
#define DTB_MAX_CPUS 8u                 // ARCH 20.7
#define DTB_CPU_NO_NUMBER (~0ull)
enum dtb_cpu_start {
    DTB_CPU_UNNAMED,                    // it has no `enable-method`
    DTB_CPU_PSCI,
    DTB_CPU_SPIN,                       // it waits until the word at `release` is an address
    DTB_CPU_OTHER,                      // a way nobody knows, or one that contradicts itself
};
struct dtb_cpu {
    u64 mpidr;                          // its `reg`, the affinity that MPIDR_EL1 has;
                                        // DTB_CPU_NO_NUMBER when that cannot be read
    u64 release;
    u32 capacity;                       // `capacity-dmips-mhz` (ARCH 8.4.4), 0 without one
    enum dtb_cpu_start start;
};
// How many there are, those past DTB_MAX_CPUS too; dtb_cpu has only the first ones.
u32 dtb_cpu_count(void);
bool dtb_cpu(u32 idx, struct dtb_cpu *cpu);

// PSCI calling-convention method. Encoded as:
//   DTB_PSCI_NONE = 0  — no /psci node, or method missing/unknown.
//   DTB_PSCI_HVC  = 1  — /psci/method = "hvc" (QEMU virt default).
//   DTB_PSCI_SMC  = 2  — /psci/method = "smc" (most ARM bare metal).
//
// PSCI version not exposed — assume PSCI 0.2+ standard function IDs
// (CPU_ON_64 = 0xc4000003, CPU_OFF = 0x84000002). Older PSCI variants
// with custom IDs fall back to NONE; if a future board needs them the
// /psci/cpu_on overrides can be exposed via a richer API.
typedef enum dtb_psci_method {
    DTB_PSCI_NONE = 0,
    DTB_PSCI_HVC  = 1,
    DTB_PSCI_SMC  = 2,
} dtb_psci_method_t;

dtb_psci_method_t dtb_psci_method(void);

// PCI MSI discovery follows the host's msi-map/msi-parent, never the first
// controller-compatible node. No match, ambiguity or malformed data leaves
// *out untouched. Register addresses include ancestor ranges translation.
#define DTB_MSI_V2M 1u
#define DTB_MSI_ITS 2u
struct dtb_pci_msi {
    u64 pa, size;
    u32 kind, node, device_id;
    u32 spi_base, spi_count; // zero = use MSI_TYPER; overrides are paired
};
bool dtb_pci_msi_route(u16 requester_id, struct dtb_pci_msi *out);
// Enumerate all recognized MSI frames, including controllers not linked to
// this PCI host. Kernel MMIO protection must cover those frames too.
bool dtb_msi_controller_n(u32 index, struct dtb_pci_msi *out);
// Validate that the MSI node belongs to the initialized distributor.
bool dtb_msi_parent_matches(u32 controller_node, u64 distributor_pa);
#ifdef KERNEL_TESTS
// Decode the PCI binding's four-cell map. Exposed for hostile-input tests;
// accepts byte-aligned data, validates every row and rejects ambiguous matches.
bool dtb_msi_map_decode(const u8 *data, u32 length, u32 mask, u16 rid,
                        u32 *phandle, u32 *device_id);
#endif // KERNEL_TESTS

// =============================================================================
// Tree-walk API (Menagerie devhw — the DTB published as a walkable tree).
// =============================================================================
//
// The point-lookup API above (dtb_get_compat_reg, ...) answers "where is the
// node matching compatible X?" — sufficient for the kernel's own driver
// discovery, but it cannot ENUMERATE the tree the way the warden + userspace
// drivers must (walk the node hierarchy, read arbitrary properties). This
// layer exposes the FDT structure block as a navigable node tree without
// copying it: a node is identified by the structure-block byte offset of its
// FDT_BEGIN_NODE token (the root node is offset 0 — DTB_NODE_ROOT); a property
// by the offset of its FDT_PROP token. These offsets are stable for the
// kernel's lifetime (nothing moves in the relocated buffer, and nothing is
// written to it after dtb_wipe_seeds) and fit the devhw qid encoding
// (docs/reference). Every entry point is a no-op returning false if dtb_init
// has not run, and bounds-checks its offset against the structure/strings
// block before dereferencing — a malformed offset is rejected, never followed
// into arbitrary memory.

#define DTB_NODE_ROOT 0u

// One direct child of a node — either a sub-node (a directory in the devhw
// view) or a property (a file). `off` is the structure-block offset of the
// child's FDT_BEGIN_NODE token (when is_node) or its FDT_PROP token (when a
// property). `name` / `data` point into the DTB blob (kernel-lifetime, never
// freed); the caller must not write through them.
struct dtb_node_entry {
    bool          is_node;     // true: a sub-node (directory); false: a property (file)
    u32           off;         // struct-block offset of the child's BEGIN_NODE / FDT_PROP token
    const char   *name;        // unit-name (sub-node) or property name; NUL-terminated
    u32           namelen;     // strlen(name)
    const u8     *data;        // property value (NULL for a sub-node)
    u32           datalen;     // property length (0 for a sub-node)
};

// Validate that `node_off` names a BEGIN_NODE; return its unit-name. The root
// node's name is "" (empty). Returns false on a malformed / out-of-range
// offset. `out_name` / `out_namelen` are optional (NULL to ignore — use it as
// a pure validity probe).
bool dtb_node_at(u32 node_off, const char **out_name, u32 *out_namelen);

// Iterate a node's DIRECT contents (sub-nodes + properties) in document order.
// Start with *cursor = 0; each call fills *out, advances *cursor past the
// entry, and returns true while entries remain; returns false at end-of-node
// (or on a malformed / out-of-range node_off). The cursor is an OPAQUE resume
// position (a structure-block offset, NEVER 0 after the first entry, strictly
// increasing) — the caller passes it back unchanged; it doubles as the devhw
// readdir cookie. Single-entry-per-call (the readdir/walk drivers loop).
bool dtb_node_iter(u32 node_off, u32 *cursor, struct dtb_node_entry *out);

// Read a property given the structure-block offset of its FDT_PROP token
// (the offset an iter / walk handed out). Writes name / data / len. Returns
// false on a malformed / out-of-range offset. Optional out-params (NULL ok).
bool dtb_prop_at(u32 prop_off, const char **out_name,
                 const u8 **out_data, u32 *out_len);

// Parent node offset (for ".."). The root (DTB_NODE_ROOT) is its own parent.
// Returns false on a malformed / not-found node_off. O(tree) — the FDT stores
// no parent pointer, so this re-walks; ".." is resolver-handled in the common
// path (stalk pops the trail) so this is a robustness / direct-call fallback.
bool dtb_node_parent(u32 node_off, u32 *out_parent_off);

// How many times the root /chosen node's bootargs holds `token` as a complete
// whitespace-delimited word. Only the first /chosen and its first bootargs
// are read. The launcher's boot-time declarations arrive here (QEMU turns
// -append into /chosen/bootargs), one word per device instance it attached;
// the DTB is the trusted bootloader's and nothing at runtime alters it.
#ifdef KERNEL_TESTS
u32 dtb_bootargs_count(const char *token);
#endif // KERNEL_TESTS
bool dtb_bootargs_has_token(const char *token);

// The whole number below `limit` behind `name`, which ends in '='. False without
// such a word, with two of them, and with anything else behind the name. joey
// reads the same words by the same rule (bootarg_after and bootarg_number);
// tools/test-joey-disks.py runs both over the same lines.
bool dtb_bootargs_number(const char *name, u32 limit, u32 *out);

// Whether the one word that begins with `name`, which ends in '=', goes on with `value` and ends there.
// OTHER: it goes on in another way, the name stands there twice (alike or not), or the word may have been cut.
enum dtb_word { DTB_WORD_NONE, DTB_WORD_IS, DTB_WORD_OTHER };
enum dtb_word dtb_bootargs_word(const char *name, const char *value);

#ifdef KERNEL_TESTS
// The word test both apply, over `len` bytes of a bootargs string: never a
// substring (serial-sak=10 does not answer serial-sak=1), and a NUL ends the
// string within `len`.
u32 dtb_bootargs_scan_count(const u8 *args, u32 len, const char *token);
bool dtb_bootargs_scan(const u8 *args, u32 len, const char *token);
bool dtb_bootargs_scan_number(const u8 *args, u32 len, const char *name, u32 limit, u32 *out);
enum dtb_word dtb_bootargs_scan_word(const u8 *args, u32 len, const char *name, const char *value);
#endif // KERNEL_TESTS

#endif // THYLACINE_DTB_H
