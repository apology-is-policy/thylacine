// P3-Eb: exec_setup tests.
//
// Five tests exercise exec_setup's address-space population:
//
//   exec.setup_smoke
//     Synthesize a minimal valid ELF; call exec_setup; verify VMAs
//     installed at expected vaddrs with expected prot; verify user
//     stack VMA installed at top of user-VA; verify entry + sp out.
//
//   exec.setup_segment_data_copied
//     ELF with a PT_LOAD segment containing recognizable bytes;
//     verify the bytes are present in the BURROW's backing pages
//     (read via direct map).
//
//   exec.setup_constraints
//     NULL Proc, NULL blob, kproc rejected, p with existing VMAs
//     rejected, unaligned segment vaddr rejected, ELF parse errors
//     surfaced as -1.
//
//   exec.setup_multi_segment
//     ELF with text RX + rodata R + data RW segments; verify all
//     three VMAs installed with correct prot bits; verify user
//     stack VMA also installed.
//
//   exec.setup_lifecycle_round_trip
//     exec_setup + proc_free → all backing pages return to baseline
//     (sub-tables freed by P3-Db walker; segment + stack VMOs freed
//     by mapping_count→0 at vma_drain since burrow_unref already dropped
//     the caller-held handle in exec_setup).

#include "test.h"

#include <thylacine/elf.h>
#include <thylacine/exec.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/thread.h>   // Design D Leg A: a fake execing Thread
#include <thylacine/types.h>
#include <thylacine/vma.h>
#include <thylacine/burrow.h>
#include <thylacine/dev.h>       // #45: the blob-serving stub Dev
#include <thylacine/spoor.h>     // #45: spoor_alloc for the from_spoor path
#include <thylacine/image.h>     // #45: Image-cache counters (dispatch proof)
#include <thylacine/addrspace.h> // LINEAGE L-2: the detached build target

#include <thylacine/env.h>       // #140: env_create/env_write for the envp frame
#include <thylacine/errno.h>     // #140: T_E_2BIG
#include <thylacine/syscall.h>   // SYS_SPAWN_ARGV_DATA_MAX
#include "../../mm/phys.h"
#include "../../mm/slub.h"       // #140: kmalloc for the oversize-env probe
#include "../../arch/arm64/hwfeat.h"   // g_hw_features.linux_hwcap (AT_HWCAP)

#define ELF_BLOB_SIZE 16384   // 4 pages: headers + 3 one-page segments (#45)
// elf_load wants 8-byte alignment (R5-G F61); a fixture has 16.
static u8 *exec_blob(void) {
    static void *slot;
    return test_fixture(&slot, ELF_BLOB_SIZE);
}
_Static_assert(_Alignof(struct Elf64_Ehdr) <= 16, "a fixture is aligned for the header");

static void zero_blob(void) {
    for (size_t i = 0; i < ELF_BLOB_SIZE; i++) exec_blob()[i] = 0;
}

// Build a minimal ELF in exec_blob() with `n_loads` PT_LOAD segments.
// Each segment's flags come from `flags[i]`; vaddr starts at 0x10000
// and steps by 0x10000 (each segment is one page = 0x1000 memsz with
// generous spacing). file_offset packs the segments after the headers
// (page-aligned).
//
// `filesz_bytes`: each segment's filesz; pass the same value for all.
//                 Bytes [file_offset .. file_offset + filesz_bytes)
//                 of the blob are written by the caller (via
//                 exec_blob()[file_offset + i]) before exec_setup runs.
//
// Returns total blob size.
static size_t build_elf(const u32 *flags, int n_loads, u64 filesz_bytes) {
    zero_blob();

    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)exec_blob();

    eh->e_ident[EI_MAG0]    = ELFMAG0;
    eh->e_ident[EI_MAG1]    = ELFMAG1;
    eh->e_ident[EI_MAG2]    = ELFMAG2;
    eh->e_ident[EI_MAG3]    = ELFMAG3;
    eh->e_ident[EI_CLASS]   = ELFCLASS64;
    eh->e_ident[EI_DATA]    = ELFDATA2LSB;
    eh->e_ident[EI_VERSION] = EV_CURRENT;
    eh->e_ident[EI_OSABI]   = ELFOSABI_NONE;

    eh->e_type      = ET_EXEC;
    eh->e_machine   = EM_AARCH64;
    eh->e_version   = EV_CURRENT;
    eh->e_entry     = 0x10000;
    eh->e_phoff     = sizeof(struct Elf64_Ehdr);
    eh->e_shoff     = 0;
    eh->e_flags     = 0;
    eh->e_ehsize    = sizeof(struct Elf64_Ehdr);
    eh->e_phentsize = sizeof(struct Elf64_Phdr);
    eh->e_phnum     = (u16)n_loads;
    eh->e_shentsize = 0;
    eh->e_shnum     = 0;
    eh->e_shstrndx  = 0;

    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + eh->e_phoff);

    // Page-align each segment's file_offset. Pack them at PAGE_SIZE
    // intervals starting at PAGE_SIZE (so headers occupy [0, PAGE_SIZE)).
    for (int i = 0; i < n_loads; i++) {
        ph[i].p_type   = PT_LOAD;
        ph[i].p_flags  = flags[i];
        ph[i].p_offset = (u64)PAGE_SIZE * (u64)(i + 1);
        ph[i].p_vaddr  = 0x10000ull + (u64)i * 0x10000ull;
        ph[i].p_paddr  = ph[i].p_vaddr;
        ph[i].p_filesz = filesz_bytes;
        ph[i].p_memsz  = 0x1000;
        ph[i].p_align  = 0x1000;
    }

    // Total blob size: max file_offset + filesz, rounded up to page.
    return (size_t)PAGE_SIZE * (size_t)(n_loads + 1);
}

// Build a one-segment ELF whose PT_LOAD spans file offset 0 — so it
// COVERS the ELF header + program-header table. This is the real-binary
// shape (the first PT_LOAD always includes the headers); it lets
// exec_build_init_stack resolve a non-zero AT_PHDR. Returns blob size.
static size_t build_elf_phdrs_loaded(void) {
    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/0);
    // Repoint segment 0 to file offset 0 with a filesz that spans the
    // Ehdr (64) + one Phdr (56) = 120 bytes. (build_elf packs segment 0
    // at file_offset PAGE_SIZE, which does NOT cover the phdrs.)
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)
        (exec_blob() + sizeof(struct Elf64_Ehdr));
    ph[0].p_offset = 0;
    ph[0].p_filesz = 512;
    return size;
}


// =============================================================================
// #45 / REVENANT 4.6: the from_spoor PT_LOAD dispatch.
//
// A stub Dev serving file bytes straight from exec_blob(), so
// exec_setup_from_spoor runs against a synthetic "file" with no FS. Proves the
// generalized gate: NON-WRITABLE segments (R+X text AND R-only rodata) route
// file-backed through the Image cache; writable data stays eager anon
// (I-36 condition 4). Fails on the pre-#45 gate by construction (rodata would
// come back BURROW_TYPE_ANON and only ONE Image entry would be created).
// =============================================================================

static size_t g_blob_dev_size;

// A read inside the file from this offset on fails with this rc; 0 is off. Past the end a
// read is still EOF, so a load that has its header can reach a segment's read.
static long g_blob_read_fail_rc;
static s64 g_blob_read_fail_from;

static long blob_dev_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c;
    if (n <= 0 || off < 0 || (u64)off >= (u64)g_blob_dev_size) return 0;
    if (g_blob_read_fail_rc != 0 && off >= g_blob_read_fail_from) return g_blob_read_fail_rc;
    size_t avail = g_blob_dev_size - (size_t)off;
    size_t want  = (size_t)n < avail ? (size_t)n : avail;
    u8 *b = (u8 *)buf;
    for (size_t i = 0; i < want; i++) b[i] = exec_blob()[(size_t)off + i];
    return (long)want;
}

// Models a content server: its images are shared and cached (vote 114).
static bool fake_content_versioned(struct Spoor *c) {
    (void)c;
    return true;
}

static struct Dev g_blob_dev = {
    .dc   = '?',
    .name = "execblob",
    .read = blob_dev_read,
    .content_versioned = fake_content_versioned,
};


static struct Proc *make_proc(void) {
    return proc_alloc();
}

static void drop_proc(struct Proc *p) {
    if (!p) return;
    p->state = 2;     // PROC_STATE_ZOMBIE
    proc_free(p);
}

// LINEAGE L-4a: exec's stack and its writable segments are backed by SPARSE
// ANON_LAZY Burrows, so a test reading exec's output back cannot walk a single
// contiguous `->pages` chunk -- it goes slot by slot. Returns the direct-map
// address of byte `off` within the Burrow, or NULL if that slot is not resident.
//
// Every caller below reads a run that lies wholly inside ONE page (the init frame
// is EXEC_INIT_STACK_SIZE bytes at the top of the stack; the data-segment checks are the first 256
// bytes), so one lookup covers each. A run that spanned a page boundary would need
// to re-look-up at the crossing -- separate pages are not contiguous in the direct
// map, which is the whole point of the sparse representation.
static u8 *lazy_byte(struct Burrow *v, u64 off) {
    u8 *pg = (u8 *)burrow_lazy_slot_kva(v, (size_t)(off / PAGE_SIZE));
    return pg ? pg + (off % PAGE_SIZE) : NULL;
}

void test_exec_from_spoor_rodata_dispatch(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // text RX @ 0x10000 (file 0x1000), rodata R @ 0x20000 (file 0x2000),
    // data RW @ 0x30000 (file 0x3000); each filesz == memsz == one page.
    u32 flags[3] = { PF_R | PF_X, PF_R, PF_R | PF_W };
    size_t size = build_elf(flags, 3, /*filesz=*/0x1000);
    // Recognizable bytes in the RW data segment (proves the eager copy still
    // reads through the Dev). The FILE segments are not faulted here -- their
    // content path is demand_page.file_rodata_prot / file_smoke.
    for (size_t i = 0; i < 0x20; i++) exec_blob()[0x3000 + i] = (u8)(0xE0 + i);
    g_blob_dev_size = size;

    u64 creates0 = image_cache_creates_for_test();

    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0x45C0DEull;      // distinct Image key vs any other test
    exe->qid.vers = 7;

    u64 entry = 0, sp = 0;
    int rc = exec_setup_from_spoor(p, exe, size, NULL, 0, NULL, 0, 0, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_setup_from_spoor");
    TEST_EXPECT_EQ(entry, (u64)0x10000, "entry == e_entry");

    struct Vma *text = vma_lookup(p, 0x10000ull);
    struct Vma *ro   = vma_lookup(p, 0x20000ull);
    struct Vma *rw   = vma_lookup(p, 0x30000ull);
    TEST_ASSERT(text != NULL && ro != NULL && rw != NULL, "three VMAs");
    TEST_EXPECT_EQ(text->prot, VMA_PROT_RX,   "text prot RX");
    TEST_EXPECT_EQ(ro->prot,   VMA_PROT_READ, "rodata prot R-only");
    TEST_EXPECT_EQ(rw->prot,   VMA_PROT_RW,   "data prot RW");
    TEST_EXPECT_EQ((int)text->burrow->type, (int)BURROW_TYPE_FILE,
        "text FILE-backed");
    TEST_EXPECT_EQ((int)ro->burrow->type, (int)BURROW_TYPE_FILE,
        "rodata FILE-backed (the #45 gate)");
    TEST_EXPECT_EQ((int)rw->burrow->type, (int)BURROW_TYPE_ANON_LAZY,
        "data private ANON_LAZY (I-36 condition 4 unchanged: writable is never "
        "file-backed -- LINEAGE L-4a made the anon backing sparse, not shared)");
    TEST_EXPECT_EQ(image_cache_creates_for_test() - creates0, 2,
        "two Image entries created (text + rodata)");

    // The private RW copy carried the file bytes (L-4a: read through the sparse
    // slot; the BYTES are what this asserts, and they are unchanged).
    u8 *rwb = lazy_byte(rw->burrow, 0);
    TEST_ASSERT(rwb != NULL, "data page 0 populated by exec");
    TEST_EXPECT_EQ((u64)rwb[0],    (u64)0xE0, "data byte 0 copied from the file");
    TEST_EXPECT_EQ((u64)rwb[0x1f], (u64)0xFF, "data byte 0x1f copied from the file");

    // Teardown: unmap (drop_proc) -> both Image entries go idle -> evict frees
    // the FILE Burrows (each clunks its adopted spoor ref) -> our own ref last.
    drop_proc(p);
    image_cache_evict_idle_for_test();
    spoor_clunk(exe);
}

// #149: an UNALIGNED non-writable segment must not take the file-backed arm.
//
// The R-2 fault arm derives each page's file position as
// `v->file_offset + (burrow_byte_off & ~(PAGE_SIZE-1))`, which is only the
// segment's own bytes when Burrow offset 0 IS the segment's start. Rather than
// teach that audited arm and the qid-keyed Image cache about an intra-page
// lead, exec_load_into's file_shareable gate keeps unaligned segments off it --
// so REVENANT section 4.6's burrow-offset-0 == seg->vaddr identity stays true
// by CONSTRUCTION rather than by assumption. The degradation is private
// instead of shared: it loads correctly and merely forgoes the Image cache.
//
// Nothing measured produces this shape (0 of 20 Alpine ELFs has an unaligned
// non-writable PT_LOAD -- the unaligned one is always the writable data
// segment). That is exactly why it is worth pinning: it is the case the fix
// has to be right about without any real binary to catch it.
void test_exec_unaligned_stays_off_image_cache(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // text RX @ 0x10000 (aligned -> file-backed), rodata R @ 0x20000 + 0x2e0
    // (unaligned -> must degrade to the private eager arm).
    u32 flags[2] = { PF_R | PF_X, PF_R };
    size_t size = build_elf(flags, 2, /*filesz=*/0x100);

    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)exec_blob();
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + eh->e_phoff);
    ph[1].p_vaddr  += 0x2e0;
    ph[1].p_paddr   = ph[1].p_vaddr;
    ph[1].p_offset += 0x2e0;
    ph[1].p_memsz   = 0x100;             // filesz == memsz: file_shareable but
                                         // for the alignment term
    g_blob_dev_size = size;

    u64 creates0 = image_cache_creates_for_test();

    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0x149A11Cull;        // distinct Image key
    exe->qid.vers = 1;

    u64 entry = 0, sp = 0;
    TEST_EXPECT_EQ(exec_setup_from_spoor(p, exe, size, NULL, 0, NULL, 0, 0, &entry, &sp),
                   0, "the unaligned rodata segment still loads");

    struct Vma *text = vma_lookup(p, 0x10000ull);
    struct Vma *ro   = vma_lookup(p, 0x20000ull);
    TEST_ASSERT(text != NULL && ro != NULL, "both VMAs");
    TEST_EXPECT_EQ((int)text->burrow->type, (int)BURROW_TYPE_FILE,
        "the ALIGNED text segment is still file-backed");
    TEST_EXPECT_EQ((int)ro->burrow->type, (int)BURROW_TYPE_ANON_LAZY,
        "the UNALIGNED rodata segment degraded to the private eager arm");
    TEST_EXPECT_EQ(image_cache_creates_for_test() - creates0, 1,
        "exactly ONE Image entry -- the unaligned segment created none");

    drop_proc(p);
    image_cache_evict_idle_for_test();
    spoor_clunk(exe);
}

// #45 audit F1: a crafted ELF whose R+X and R-only PT_LOADs share an IDENTICAL
// file window (same file_offset + filesz, distinct vaddrs). The prot-less Image
// key (pre-fix) resolved BOTH to the SAME FILE Burrow -> one physical page
// mapped at both an executable and a non-executable prot; a rodata-first fill
// (no I-cache sync) then a text resident-hit executed stale I-cache lines
// (#317 hazard). The fix keys on `exec`, so the two segments get DISTINCT
// Burrows. This test asserts distinct Burrows + TWO Image creates; it FAILS on
// the pre-fix code by construction (same Burrow pointer, one create).
void test_exec_from_spoor_aliased_window_distinct(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // seg0 R+X @ 0x10000, seg1 R-only @ 0x20000 -- both point at file 0x1000.
    u32 flags[2] = { PF_R | PF_X, PF_R };
    size_t size = build_elf(flags, 2, /*filesz=*/0x1000);
    // Repoint seg1's file_offset onto seg0's window (the alias). build_elf packs
    // seg1 at file 0x2000; make it 0x1000 == seg0. The blob at 0x1000 backs both.
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)
        (exec_blob() + sizeof(struct Elf64_Ehdr));
    ph[1].p_offset = ph[0].p_offset;    // == 0x1000; same (file_offset, size)
    g_blob_dev_size = size;

    u64 creates0 = image_cache_creates_for_test();

    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0xA11A5ull;         // distinct Image key vs other tests
    exe->qid.vers = 3;

    u64 entry = 0, sp = 0;
    int rc = exec_setup_from_spoor(p, exe, size, NULL, 0, NULL, 0, 0, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_setup_from_spoor (aliased window)");

    struct Vma *text = vma_lookup(p, 0x10000ull);
    struct Vma *ro   = vma_lookup(p, 0x20000ull);
    TEST_ASSERT(text != NULL && ro != NULL, "both VMAs");
    TEST_EXPECT_EQ((int)text->burrow->type, (int)BURROW_TYPE_FILE, "text FILE");
    TEST_EXPECT_EQ((int)ro->burrow->type,   (int)BURROW_TYPE_FILE, "rodata FILE");
    // THE FIX: distinct Burrows despite the identical file window.
    TEST_ASSERT(text->burrow != ro->burrow,
        "aliased-window R+X and R-only resolve to DISTINCT Burrows (no dual-prot)");
    TEST_EXPECT_EQ(image_cache_creates_for_test() - creates0, 2,
        "TWO Image entries -- the exec bit splits the aliased key (fails pre-fix)");

    drop_proc(p);
    image_cache_evict_idle_for_test();
    spoor_clunk(exe);
}

// A shortfall on any mapping the boot blob's arm makes reads ENOMEM, never a malformed
// binary's -1. The vDSO is best-effort: a refusal there costs the page, and exec goes on.
void test_exec_vma_refused_says_enomem(void) {
    u32 flags[2] = { PF_R | PF_X, PF_R | PF_W };
    size_t size = build_elf(flags, 2, /*filesz=*/0x100);
    u32 refused = 0, best_effort = 0;
    for (u32 skip = 0; skip < 16; skip++) {
        struct Proc *p = make_proc();
        TEST_ASSERT(p != NULL, "proc_alloc");
        u64 entry = 0, sp = 0;
        kmem_cache_test_refuse("vma", skip);
        int rc = exec_setup(p, exec_blob(), size, &entry, &sp);
        bool fired = kmem_cache_test_refused();
        drop_proc(p);
        if (!fired) {
            TEST_EXPECT_EQ(rc, 0, "exec runs through once every Vma has been asked for");
            break;
        }
        if (rc == 0) { best_effort++; continue; }
        refused++;
        TEST_EXPECT_EQ(rc, -(int)T_E_NOMEM, "a refused Vma says ENOMEM");
    }
    TEST_EXPECT_EQ(refused, 4u, "two segments, the stack and its guard each asked for one");
    TEST_EXPECT_EQ(best_effort, 1u, "the vDSO, and nothing else, may refuse and exec go on");
}

// The same on the file's arm, the one sys_execve takes, where a -1 reads as EINVAL. Text
// and rodata map the shared image, and the data segment is its own Burrow.
void test_exec_load_vma_refused_says_enomem(void) {
    (void)image_cache_evict_idle_for_test();
    u32 flags[3] = { PF_R | PF_X, PF_R, PF_R | PF_W };
    size_t size = build_elf(flags, 3, /*filesz=*/0x1000);
    g_blob_dev_size = size;
    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0xE11A5ull;         // distinct Image key vs other tests
    exe->qid.vers = 1;
    u32 refused = 0, best_effort = 0;
    for (u32 skip = 0; skip < 16; skip++) {
        struct AddrSpace *nas = addrspace_alloc(proc_default_page_budget());
        TEST_ASSERT(nas != NULL, "addrspace_alloc");
        u64 entry = 0, sp = 0;
        kmem_cache_test_refuse("vma", skip);
        int rc = exec_load_into(nas, /*exempt=*/false, /*nsp=*/NULL, exe, size, NULL, 0,
                                NULL, 0, 0, NULL, 0, 0, &entry, &sp);
        bool fired = kmem_cache_test_refused();
        vma_drain_in(nas);
        addrspace_unref(nas);
        if (!fired) {
            TEST_EXPECT_EQ(rc, 0, "the load runs through once every Vma has been asked for");
            break;
        }
        if (rc == 0) { best_effort++; continue; }
        refused++;
        TEST_EXPECT_EQ(rc, -T_E_NOMEM, "a refused Vma says ENOMEM on the file's arm");
    }
    (void)image_cache_evict_idle_for_test();
    spoor_clunk(exe);
    TEST_EXPECT_EQ(refused, 5u, "three segments, the stack and its guard each asked for one");
    TEST_EXPECT_EQ(best_effort, 1u, "the vDSO, and nothing else, may refuse and the load go on");
}

void test_exec_setup_smoke(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/0);

    u64 entry = 0, sp = 0;
    int rc = exec_setup(p, exec_blob(), size, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_setup smoke should succeed");
    TEST_EXPECT_EQ(entry, (u64)0x10000,            "entry == ELF e_entry");
    TEST_EXPECT_EQ(sp,    EXEC_USER_STACK_TOP - EXEC_INIT_STACK_SIZE,
        "sp == stack top minus the System V startup frame");

    // Segment VMA at vaddr 0x10000.
    struct Vma *seg_vma = vma_lookup(p, 0x10000ull);
    TEST_ASSERT(seg_vma != NULL,                   "segment VMA visible");
    TEST_EXPECT_EQ(seg_vma->prot, VMA_PROT_RX,     "segment prot RX");

    // User stack VMA — lookup should hit anywhere in [BASE, TOP).
    struct Vma *stack_vma = vma_lookup(p, EXEC_USER_STACK_BASE);
    TEST_ASSERT(stack_vma != NULL,                 "stack VMA visible at base");
    TEST_EXPECT_EQ(stack_vma->prot, VMA_PROT_RW,   "stack prot RW");

    drop_proc(p);
}

void test_exec_setup_segment_data_copied(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // Single text segment, RX, with 256 bytes of data.
    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/256);

    // Write recognizable bytes into the segment payload.
    // Segment file_offset = PAGE_SIZE.
    for (size_t i = 0; i < 256; i++) {
        exec_blob()[PAGE_SIZE + i] = (u8)(i ^ 0x5A);
    }

    u64 entry = 0, sp = 0;
    int rc = exec_setup(p, exec_blob(), size, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_setup with data");

    // Verify the bytes are now in the segment's BURROW via vma_lookup
    // → vma->burrow->pages → direct map.
    struct Vma *vma = vma_lookup(p, 0x10000ull);
    TEST_ASSERT(vma != NULL, "segment VMA");
    TEST_ASSERT(vma->burrow != NULL, "VMA has BURROW");
    TEST_ASSERT(vma->burrow->pages != NULL, "BURROW has backing pages");

    u8 *burrow_kva = (u8 *)pa_to_kva(page_to_pa(vma->burrow->pages));
    for (size_t i = 0; i < 256; i++) {
        u8 want = (u8)(i ^ 0x5A);
        TEST_EXPECT_EQ(burrow_kva[i], want, "segment byte at offset i");
    }
    // Tail of the page (256 .. PAGE_SIZE) should be zero.
    for (size_t i = 256; i < PAGE_SIZE; i++) {
        TEST_EXPECT_EQ(burrow_kva[i], (u8)0, "tail zero-padded");
    }

    drop_proc(p);
}

void test_exec_setup_constraints(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/0);

    u64 entry, sp;

    // NULL Proc.
    TEST_EXPECT_EQ(exec_setup(NULL, exec_blob(), size, &entry, &sp), -1,
        "NULL Proc rejected");

    // NULL blob.
    TEST_EXPECT_EQ(exec_setup(p, NULL, size, &entry, &sp), -1,
        "NULL blob rejected");

    // NULL out params.
    TEST_EXPECT_EQ(exec_setup(p, exec_blob(), size, NULL, &sp), -1,
        "NULL entry_out rejected");
    TEST_EXPECT_EQ(exec_setup(p, exec_blob(), size, &entry, NULL), -1,
        "NULL sp_out rejected");

    // Bad ELF — surface ELF_LOAD_BAD_MAGIC as -1.
    exec_blob()[0] = 0;     // corrupt magic
    TEST_EXPECT_EQ(exec_setup(p, exec_blob(), size, &entry, &sp), -1,
        "bad ELF magic surfaces as -1");

    // #149 REPLACED the unaligned-vaddr reject that used to live here: an
    // unaligned p_vaddr is legal ELF and now loads (exec.unaligned_segment_*
    // below assert the positive behaviour). What remains a constraint is a
    // DEGENERATE segment -- memsz 0 has no pages to map and seg_geometry
    // refuses it.
    size = build_elf(flags, 1, /*filesz=*/0);
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)
        (exec_blob() + sizeof(struct Elf64_Ehdr));
    ph[0].p_memsz = 0;
    TEST_EXPECT_EQ(exec_setup(p, exec_blob(), size, &entry, &sp), -1,
        "degenerate PT_LOAD (memsz 0) rejected");

    drop_proc(p);
}

// #149: an unaligned PT_LOAD vaddr LOADS. It maps from the page FLOOR with the
// segment's own bytes `lead` in, and the leading slack reads ZERO.
//
// The discrimination that matters is the SLACK. The file bytes immediately
// BEFORE the segment's file_offset are poisoned with a recognizable non-zero
// pattern first, so "the slack is zero" proves the loader did NOT read from
// floor(file_offset) -- Linux's behaviour, and a real (if small) exposure of
// file content no segment claims. Without the poison the assertion would pass
// on a loader that read the whole first page from a blob that happens to be
// zero there: a control has to DISCRIMINATE, not merely detect.
//
// This is the EAGER arm (PF_X). exec.unaligned_lazy_segment_loads covers the
// sparse arm, which is the one every real binary's data segment actually takes.
void test_exec_unaligned_segment_loads(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    const u64 lead = 0x2e0;              // busybox's real intra-page offset
    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/256);

    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)exec_blob();
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + eh->e_phoff);
    ph[0].p_vaddr  += lead;              // 0x10000 -> 0x102e0
    ph[0].p_paddr   = ph[0].p_vaddr;
    ph[0].p_offset += lead;              // congruent, as ELF requires
    eh->e_entry     = ph[0].p_vaddr;     // entry must stay inside the segment

    for (size_t i = 0; i < 256; i++)                       // the segment's bytes
        exec_blob()[PAGE_SIZE + lead + i] = (u8)(i ^ 0x5A);
    for (size_t i = 0; i < lead; i++)                      // the poison
        exec_blob()[PAGE_SIZE + i] = 0xAB;

    u64 entry = 0, sp = 0;
    TEST_EXPECT_EQ(exec_setup(p, exec_blob(), size, &entry, &sp), 0,
        "an unaligned PT_LOAD vaddr loads (#149)");
    TEST_EXPECT_EQ(entry, ph[0].p_vaddr, "entry is the unaligned vaddr");

    struct Vma *vma = vma_lookup(p, 0x10000ull);
    TEST_ASSERT(vma != NULL && vma->burrow != NULL, "VMA at the page floor");
    TEST_EXPECT_EQ(vma->vaddr_start, (u64)0x10000,
        "the VMA starts at the page FLOOR, not at p_vaddr");

    u8 *kva = (u8 *)pa_to_kva(page_to_pa(vma->burrow->pages));
    for (size_t i = 0; i < lead; i++)
        TEST_EXPECT_EQ(kva[i], (u8)0,
            "leading slack is ZERO -- the file's 0xAB was not mapped");
    for (size_t i = 0; i < 256; i++)
        TEST_EXPECT_EQ(kva[lead + i], (u8)(i ^ 0x5A), "segment byte at vaddr+i");
    TEST_EXPECT_EQ(kva[lead + 256], (u8)0, "the bss tail is still zero");

    drop_proc(p);
}

// #149: the SPARSE arm of the same property -- and the one that matters, since
// W^X means the unaligned segment in a real binary is always the writable data
// segment (measured: 20 of 20 ELFs in a stock Alpine rootfs), which
// seg_may_be_sparse routes to a demand-zero ANON_LAZY Burrow. Here the leading
// slack is zero because the fault arm zero-fills, not because of KP_ZERO, so it
// is a genuinely separate path from the eager test above.
void test_exec_unaligned_lazy_segment_loads(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    const u64 lead = 0x2e0;
    u32 flags[1] = { PF_R | PF_W };      // writable -> sparse
    size_t size = build_elf(flags, 1, /*filesz=*/256);

    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)exec_blob();
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + eh->e_phoff);
    ph[0].p_vaddr  += lead;
    ph[0].p_paddr   = ph[0].p_vaddr;
    ph[0].p_offset += lead;
    eh->e_entry     = ph[0].p_vaddr;

    for (size_t i = 0; i < 256; i++)
        exec_blob()[PAGE_SIZE + lead + i] = (u8)(i ^ 0x33);
    for (size_t i = 0; i < lead; i++)
        exec_blob()[PAGE_SIZE + i] = 0xCD;                  // the poison

    u64 entry = 0, sp = 0;
    TEST_EXPECT_EQ(exec_setup(p, exec_blob(), size, &entry, &sp), 0,
        "an unaligned WRITABLE PT_LOAD loads (the busybox shape)");

    struct Vma *vma = vma_lookup(p, 0x10000ull);
    TEST_ASSERT(vma != NULL && vma->burrow != NULL, "VMA at the page floor");
    TEST_EXPECT_EQ((int)vma->burrow->type, (int)BURROW_TYPE_ANON_LAZY,
        "writable backing is still sparse (L-4a unchanged)");

    u8 *pg = lazy_byte(vma->burrow, 0);
    TEST_ASSERT(pg != NULL, "page 0 populated by exec");
    for (size_t i = 0; i < lead; i++)
        TEST_EXPECT_EQ(pg[i], (u8)0,
            "leading slack is ZERO -- the file's 0xCD was not mapped");
    for (size_t i = 0; i < 256; i++)
        TEST_EXPECT_EQ(pg[lead + i], (u8)(i ^ 0x33), "segment byte at vaddr+i");

    drop_proc(p);
}

// #149: two PT_LOADs sharing a page are REFUSED, by name.
//
// The page would have to carry the earlier segment's bytes at the earlier
// segment's permissions AND this one's -- for the common text-then-data pair
// that is W and X in one PTE, which I-12 forbids outright. Linux lets the later
// mapping win the page (trailing text silently loses X); refusing is the
// fail-closed choice. Measured: 0 of 20 ELFs in a stock Alpine rootfs shares a
// page, because aarch64's 64 KiB p_align leaves segments pages apart.
void test_exec_shared_page_segments_refused(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    u32 flags[2] = { PF_R | PF_X, PF_R | PF_W };
    size_t size = build_elf(flags, 2, /*filesz=*/0x100);

    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)exec_blob();
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + eh->e_phoff);
    ph[1].p_vaddr = ph[0].p_vaddr + 0x800;    // same page as segment 0
    ph[1].p_paddr = ph[1].p_vaddr;

    u64 entry = 0, sp = 0;
    TEST_EXPECT_EQ(exec_setup(p, exec_blob(), size, &entry, &sp), -1,
        "two PT_LOADs sharing a page are refused (I-12)");

    drop_proc(p);
}

void test_exec_setup_multi_segment(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // text RX @ 0x10000, rodata R @ 0x20000, data RW @ 0x30000.
    u32 flags[3] = { PF_R | PF_X, PF_R, PF_R | PF_W };
    size_t size = build_elf(flags, 3, /*filesz=*/0);

    u64 entry, sp;
    int rc = exec_setup(p, exec_blob(), size, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_setup multi-segment");

    struct Vma *text_vma   = vma_lookup(p, 0x10000ull);
    struct Vma *rodata_vma = vma_lookup(p, 0x20000ull);
    struct Vma *data_vma   = vma_lookup(p, 0x30000ull);
    struct Vma *stack_vma  = vma_lookup(p, EXEC_USER_STACK_BASE);

    TEST_ASSERT(text_vma   != NULL, "text VMA");
    TEST_ASSERT(rodata_vma != NULL, "rodata VMA");
    TEST_ASSERT(data_vma   != NULL, "data VMA");
    TEST_ASSERT(stack_vma  != NULL, "stack VMA");

    TEST_EXPECT_EQ(text_vma->prot,   VMA_PROT_RX,         "text prot RX");
    TEST_EXPECT_EQ(rodata_vma->prot, VMA_PROT_READ,       "rodata prot R");
    TEST_EXPECT_EQ(data_vma->prot,   VMA_PROT_RW,         "data prot RW");
    TEST_EXPECT_EQ(stack_vma->prot,  VMA_PROT_RW,         "stack prot RW");

    drop_proc(p);
}

void test_exec_setup_lifecycle_round_trip(void) {
    zero_blob();   // made before the pages are counted
    u64 free_before = test_free_pages_settled();

    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    u32 flags[2] = { PF_R | PF_X, PF_R | PF_W };
    size_t size = build_elf(flags, 2, /*filesz=*/0);

    u64 entry, sp;
    int rc = exec_setup(p, exec_blob(), size, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_setup round-trip");

    drop_proc(p);

    u64 free_after = test_free_pages_settled();
    TEST_EXPECT_EQ(free_after, free_before,
        "phys_free_pages must return to baseline (no leak in exec lifecycle: "
        "segment VMOs freed via vma_drain → burrow_release_mapping → "
        "mapping_count→0 + handle_count==0 → burrow_free_internal; sub-tables "
        "freed by proc_pgtable_destroy walker)");
}

// P5-secondary-stack-guard / corvus-bringup-d audit F7: exec_map_user_
// stack installs a one-page guard VMA directly below the user stack —
// a prot==0, no-BURROW reserved range. Verifies the guard is present,
// correctly shaped, distinct from the stack VMA, and reserves the
// address range against a future mapping (vma_insert overlap rejection).
void test_exec_user_stack_guard(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/0);

    u64 entry = 0, sp = 0;
    int rc = exec_setup(p, exec_blob(), size, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_setup should succeed");

    // The guard VMA sits at [GUARD_BASE, STACK_BASE).
    struct Vma *guard = vma_lookup(p, EXEC_USER_STACK_GUARD_BASE);
    TEST_ASSERT(guard != NULL, "guard VMA visible at EXEC_USER_STACK_GUARD_BASE");
    TEST_EXPECT_EQ(guard->vaddr_start, EXEC_USER_STACK_GUARD_BASE,
        "guard VMA starts at EXEC_USER_STACK_GUARD_BASE");
    TEST_EXPECT_EQ(guard->vaddr_end, EXEC_USER_STACK_BASE,
        "guard VMA ends flush against the user stack base");
    TEST_EXPECT_EQ((u64)guard->prot, (u64)0,
        "guard VMA has prot==0 (userland_demand_page rejects every fault)");
    TEST_ASSERT(guard->burrow == NULL,
        "guard VMA has no backing BURROW");

    // The guard covers the whole page up to the stack base; nothing is
    // mapped one byte below the guard base.
    TEST_ASSERT(vma_lookup(p, EXEC_USER_STACK_BASE - 1) == guard,
        "guard VMA covers up to (but not including) the stack base");
    TEST_ASSERT(vma_lookup(p, EXEC_USER_STACK_GUARD_BASE - 1) == NULL,
        "nothing is mapped immediately below the guard");

    // The guard is a distinct VMA from the stack itself.
    struct Vma *stack = vma_lookup(p, EXEC_USER_STACK_BASE);
    TEST_ASSERT(stack != NULL && stack != guard,
        "the user stack VMA is distinct from, and above, the guard");

    // Reservation: a VMA overlapping the guard is rejected by
    // vma_insert — a future mapping allocator cannot fill the guard.
    struct Burrow *b = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(b != NULL, "burrow_create_anon for the overlap probe");
    struct Vma *intruder = vma_alloc(EXEC_USER_STACK_GUARD_BASE,
                                     EXEC_USER_STACK_GUARD_BASE + PAGE_SIZE,
                                     VMA_PROT_RW, b, 0);
    TEST_ASSERT(intruder != NULL, "vma_alloc for the overlap probe");
    TEST_EXPECT_EQ(vma_insert(p, intruder), -1,
        "a VMA overlapping the guard is rejected — the guard reserves the range");
    vma_free(intruder);          // rejected → never linked → safe to free
    burrow_unref(b);

    drop_proc(p);                // proc_free → vma_drain frees the NULL-burrow guard
}

// P6-pouch-kernel-auxv: exec_setup builds a System V process-startup
// frame (argc / argv / envp / auxv) at the top of the user stack.
// Verifies the exact byte layout against an ELF whose first PT_LOAD
// covers the program headers, so AT_PHDR resolves to a real user VA.
void test_exec_setup_auxv(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    size_t size = build_elf_phdrs_loaded();
    u64 entry = 0, sp = 0;
    int rc = exec_setup(p, exec_blob(), size, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_setup (phdrs-loaded ELF) should succeed");

    // sp sits EXEC_INIT_STACK_SIZE below the stack top and is 16-aligned.
    TEST_EXPECT_EQ(sp, EXEC_USER_STACK_TOP - EXEC_INIT_STACK_SIZE,
        "sp == EXEC_USER_STACK_TOP - EXEC_INIT_STACK_SIZE");
    TEST_EXPECT_EQ(sp & 15ull, 0ull, "sp is 16-byte aligned (AArch64 ABI)");

    // Read the frame back from the stack BURROW via the direct map.
    struct Vma *sv = vma_lookup(p, EXEC_USER_STACK_BASE);
    TEST_ASSERT(sv != NULL && sv->burrow != NULL, "stack VMA + BURROW present");
    // L-4a: the stack is sparse; the frame lives in the last page.
    u8 *fb = lazy_byte(sv->burrow, EXEC_USER_STACK_SIZE - EXEC_INIT_STACK_SIZE);
    TEST_ASSERT(fb != NULL, "init-frame page populated by exec");
    u64 *w = (u64 *)fb;

    // argc / argv / envp — all empty at v1.0.
    TEST_EXPECT_EQ(w[0], 0ull, "argc == 0");
    TEST_EXPECT_EQ(w[1], 0ull, "argv[] terminator is NULL");
    TEST_EXPECT_EQ(w[2], 0ull, "envp[] terminator is NULL");

    // auxv — eleven (a_type, a_val) pairs: AT_PHDR/PHENT/PHNUM/PAGESZ,
    // AT_HWCAP, AT_RANDOM, AT_ENTRY (D-2), AT_STACK_BASE + AT_STACK_SIZE (B-1b),
    // AT_VDSO_CLOCK (the vDSO page maps at boot -- vdso_init ran), AT_NULL last.
    TEST_EXPECT_EQ(w[3],  (u64)AT_PHDR,   "auxv[0].a_type == AT_PHDR");
    TEST_EXPECT_EQ(w[4],  0x10040ull,     "AT_PHDR == seg0 vaddr + e_phoff");
    TEST_EXPECT_EQ(w[5],  (u64)AT_PHENT,  "auxv[1].a_type == AT_PHENT");
    TEST_EXPECT_EQ(w[6],  (u64)sizeof(struct Elf64_Phdr),
        "AT_PHENT == sizeof(Elf64_Phdr) == 56");
    TEST_EXPECT_EQ(w[7],  (u64)AT_PHNUM,  "auxv[2].a_type == AT_PHNUM");
    TEST_EXPECT_EQ(w[8],  1ull,           "AT_PHNUM == e_phnum");
    TEST_EXPECT_EQ(w[9],  (u64)AT_PAGESZ, "auxv[3].a_type == AT_PAGESZ");
    TEST_EXPECT_EQ(w[10], (u64)PAGE_SIZE, "AT_PAGESZ == PAGE_SIZE");
    TEST_EXPECT_EQ(w[11], (u64)AT_HWCAP,  "auxv[4].a_type == AT_HWCAP");
    TEST_EXPECT_EQ(w[12], g_hw_features.linux_hwcap,
        "AT_HWCAP == g_hw_features.linux_hwcap");
    // FP + AdvSIMD are architecturally present on every ARMv8-A target
    // Thylacine boots on (QEMU-virt TCG/HVF; the Lazarus boards) — a
    // zero word would mean the PFR0 inverted-sentinel decode regressed.
    TEST_ASSERT((w[12] & 0x3ull) == 0x3ull,
        "AT_HWCAP carries FP|ASIMD (the PFR0 decode)");
    TEST_EXPECT_EQ(w[13], (u64)AT_RANDOM, "auxv[5].a_type == AT_RANDOM");
    // D-2: AT_ENTRY carries the image's FINAL entry. This blob is ET_EXEC,
    // so the final entry IS e_entry -- the bias is 0 and the tag must not
    // have acquired one. The ET_DYN twin is elf.pie_load_bias.
    TEST_EXPECT_EQ(w[15], (u64)AT_ENTRY,  "auxv[6].a_type == AT_ENTRY");
    TEST_EXPECT_EQ(w[16], 0x10000ull,     "AT_ENTRY == e_entry (ET_EXEC: unbiased)");
    // B-1b: the stack pair names the MAPPING exec made, not the constants it
    // was built from -- the VMA looked up above is the witness.
    TEST_EXPECT_EQ(w[17], (u64)AT_STACK_BASE, "auxv[7].a_type == AT_STACK_BASE");
    TEST_EXPECT_EQ(w[18], sv->vaddr_start,  "AT_STACK_BASE == the stack VMA's start");
    TEST_EXPECT_EQ(w[19], (u64)AT_STACK_SIZE, "auxv[8].a_type == AT_STACK_SIZE");
    TEST_EXPECT_EQ(w[20], sv->vaddr_end - sv->vaddr_start,
                   "AT_STACK_SIZE == the stack VMA's length");
    TEST_EXPECT_EQ(w[20], 8ull << 20,      "the initial stack is 8 MiB (B-1b)");
    TEST_EXPECT_EQ(w[21], (u64)AT_VDSO_CLOCK, "auxv[9].a_type == AT_VDSO_CLOCK");
    TEST_EXPECT_EQ(w[22], EXEC_USER_VDSO_BASE, "AT_VDSO_CLOCK == EXEC_USER_VDSO_BASE");
    TEST_EXPECT_EQ(w[23], (u64)AT_NULL,   "auxv[10].a_type == AT_NULL");
    TEST_EXPECT_EQ(w[24], 0ull,           "AT_NULL.a_val == 0");

    // AT_RANDOM points at the 16-byte entropy block, which must lie
    // within the user stack region.
    u64 rand_va = w[14];
    TEST_EXPECT_EQ(rand_va, sp + EXEC_INIT_RANDOM_OFFSET,
        "AT_RANDOM a_val == sp + EXEC_INIT_RANDOM_OFFSET");
    TEST_ASSERT(rand_va >= EXEC_USER_STACK_BASE &&
                rand_va + 16 <= EXEC_USER_STACK_TOP,
        "the AT_RANDOM block lies within the user stack");

    // The 16 entropy bytes are CSPRNG-populated — not all zero (a
    // genuine all-zero 16-byte draw is a 2^-128 event).
    // The AT_RANDOM block is the frame's last 16 bytes, so it shares `fb`'s page.
    u8 *rand_bytes = fb + EXEC_INIT_STACK_SIZE - 16;
    u8 rand_or = 0;
    for (int i = 0; i < 16; i++) rand_or |= rand_bytes[i];
    TEST_ASSERT(rand_or != 0, "AT_RANDOM block is CSPRNG-populated (non-zero)");

    drop_proc(p);
}

// Vote 18: a refused AT_RANDOM draw fails the exec; the image never runs on
// zeros. The boot refuses userspace on an unseeded pool, so only the hook can
// make the draw refuse here.
void test_exec_at_random_refusal_fails_exec(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    size_t size = build_elf_phdrs_loaded();
    u64 entry = 0, sp = 0;
    exec_random_refuse_for_test(true);
    int rc = exec_setup(p, exec_blob(), size, &entry, &sp);
    exec_random_refuse_for_test(false);

    // Read what the asserts need, then release the Proc, so a red here is one
    // red and not a leaked Proc besides.
    struct Vma *sv = vma_lookup(p, EXEC_USER_STACK_BASE);
    bool stack_mapped = sv != NULL && sv->burrow != NULL;
    bool frame_populated = stack_mapped &&
        lazy_byte(sv->burrow, EXEC_USER_STACK_SIZE - EXEC_INIT_STACK_SIZE) != NULL;
    drop_proc(p);
    TEST_EXPECT_EQ(rc, -1, "a refused AT_RANDOM draw fails the exec");
    TEST_EXPECT_EQ(sp, 0ull, "a refused exec hands back no stack pointer");
    TEST_ASSERT(stack_mapped,
        "the stack was mapped, so the refusal came from the frame builder");
    TEST_ASSERT(!frame_populated, "no frame page was populated: the draw precedes the frame");

    // One variable away: the hook released, the same exec succeeds.
    struct Proc *q = make_proc();
    TEST_ASSERT(q != NULL, "proc_alloc (control)");
    int served = exec_setup(q, exec_blob(), size, &entry, &sp);
    drop_proc(q);
    TEST_EXPECT_EQ(served, 0, "the same exec succeeds once the draw is served");
    TEST_ASSERT(sp != 0, "the served exec hands back a stack pointer");
}

// #140: a Proc with a real /env gets a real envp on its new image's stack.
//
// This is the test the bug survived for lack of. Every other frame test above
// runs on a Proc with an EMPTY environment, where the correct frame and the
// broken one are byte-identical -- so the whole suite passed through a kernel
// that wrote a lone NULL for envp no matter what was asked. What distinguishes
// them is a Proc that HAS variables, which is why this one sets them first.
void test_exec_setup_env_frame(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // Two variables, in creation order -- the render emits them in monotonic
    // id order, which is that order. Records: "A=1\0" (4) + "BB=22\0" (6).
    u64 ia = env_create(p, "A", 1);
    TEST_ASSERT(ia != 0, "env_create A");
    TEST_EXPECT_EQ(env_write(p, ia, 0, "1", 1), 1L, "env_write A=1");
    u64 ib = env_create(p, "BB", 2);
    TEST_ASSERT(ib != 0, "env_create BB");
    TEST_EXPECT_EQ(env_write(p, ib, 0, "22", 2), 2L, "env_write BB=22");

    const u32 envc = 2;
    const u32 env_len = 4 + 6;

    size_t size = build_elf_phdrs_loaded();
    u64 entry = 0, sp = 0;
    TEST_EXPECT_EQ(exec_setup(p, exec_blob(), size, &entry, &sp), 0,
        "exec_setup with a populated /env");

    // The frame GREW by exactly the envp vector plus its strings: two pointers
    // where the lone NULL used to sit, then the records, rounded to 16.
    u64 want = EXEC_INIT_FRAME_SIZE(0, envc, 0, env_len);
    TEST_EXPECT_EQ(sp, EXEC_USER_STACK_TOP - want,
        "sp accounts for the envp vector and its strings");
    TEST_EXPECT_EQ(sp & 15ull, 0ull, "sp is still 16-byte aligned");
    // ...and it is NOT the empty-frame size, which is what makes every
    // assertion below capable of failing.
    TEST_ASSERT(want > EXEC_INIT_STACK_SIZE,
        "the env-bearing frame is larger than the empty one");

    struct Vma *sv = vma_lookup(p, EXEC_USER_STACK_BASE);
    TEST_ASSERT(sv != NULL && sv->burrow != NULL, "stack VMA + BURROW present");
    u8 *fb = lazy_byte(sv->burrow, EXEC_USER_STACK_SIZE - want);
    TEST_ASSERT(fb != NULL, "init-frame page populated by exec");
    u64 *w = (u64 *)fb;

    TEST_EXPECT_EQ(w[0], 0ull, "argc == 0 (no argv on this path)");
    TEST_EXPECT_EQ(w[1], 0ull, "argv[] terminator is NULL");

    // envp[0..1] are real user VAs into the strings region, and envp[2] is the
    // terminator. Pre-#140 w[2] was that terminator; that it is now a POINTER
    // is the whole finding.
    u64 r_off  = (EXEC_INIT_STRUCTURED(0, envc) + 15ull) & ~15ull;
    u64 strings = sp + r_off + 16u;      // argv_data_len == 0, so envp's start here
    TEST_EXPECT_EQ(w[2], strings,        "envp[0] points at the first record");
    TEST_EXPECT_EQ(w[3], strings + 4ull, "envp[1] points past the first NUL");
    TEST_EXPECT_EQ(w[4], 0ull,           "envp[] terminator is NULL");

    // The auxv shifted by the two entries -- read AT_PHDR where it now lives.
    TEST_EXPECT_EQ(w[5], (u64)AT_PHDR, "auxv follows the envp terminator");
    TEST_EXPECT_EQ(w[6], 0x10040ull,   "AT_PHDR still resolves correctly");

    // And the bytes themselves. The frame is well under a page, so the strings
    // share `fb`'s page (lazy_byte's single-page contract).
    const char *want_bytes = "A=1\0BB=22";     // 10 bytes incl. both NULs
    u8 *s = fb + r_off + 16u;
    for (u32 i = 0; i < env_len; i++) {
        TEST_EXPECT_EQ((u64)s[i], (u64)(u8)want_bytes[i],
            "envp strings region byte");
    }

    drop_proc(p);
}

// #140: an environment too large for the frame budget is REFUSED, not
// truncated -- and refused with E2BIG, which tells a caller the request was
// well-formed and splitting it would work.
//
// EXEC_ENV_DATA_MAX (32 KiB) is reachable from a /env projection:
// ENV_MAX_ENTRIES (256) x ENV_VALUE_MAX (4096) is a megabyte, so nine
// full-size variables already exceed it. EXEC_ENV_MAX (the 512-entry vector
// bound) is NOT reachable this way -- 256 entries can never make 512 -- which
// is exactly why it exists: it bounds the vivarium's user-supplied envp walk,
// where the count is not capped by the Env table. So this drives the bound
// that a native Proc can actually hit.
void test_exec_stage_env_bounds(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // An empty environment stages to nothing, and that is a SUCCESS -- the
    // case every other exec test in this file exercises.
    char *d = (char *)0x1;                     // poisoned: must be overwritten
    u32 len = 99, count = 99;
    TEST_EXPECT_EQ(exec_stage_env(p, &d, &len, &count), 0, "empty env stages OK");
    TEST_ASSERT(d == NULL, "empty env yields no block");
    TEST_EXPECT_EQ((u64)len, 0ull, "empty env has no bytes");
    TEST_EXPECT_EQ((u64)count, 0ull, "empty env has no records");

    // One variable: a block and a count of exactly one.
    u64 id = env_create(p, "K", 1);
    TEST_ASSERT(id != 0, "env_create K");
    TEST_EXPECT_EQ(env_write(p, id, 0, "v", 1), 1L, "env_write K=v");
    TEST_EXPECT_EQ(exec_stage_env(p, &d, &len, &count), 0, "one var stages OK");
    TEST_ASSERT(d != NULL, "one var yields a block");
    TEST_EXPECT_EQ((u64)len, 4ull, "\"K=v\\0\" is four bytes");
    TEST_EXPECT_EQ((u64)count, 1ull, "one record");
    TEST_EXPECT_EQ((u64)d[3], 0ull, "the block ends in a NUL");
    TEST_EXPECT_EQ(p->call_pages, 1u, "and is one page of the call's");
    proc_call_free(p, d, len);
    TEST_EXPECT_EQ(p->call_pages, 0u, "until it is given back");
    const u32 whole = p->page_budget;
    p->page_budget = 0;
    TEST_EXPECT_EQ(exec_stage_env(p, &d, &len, &count), -(int)T_E_NOMEM, "past the budget there is none");
    p->page_budget = whole;
    TEST_ASSERT(d == NULL && p->call_pages == 0u, "and nothing is held");

    // Now overflow it. Nine values of ENV_VALUE_MAX bytes is ~36 KiB of
    // records against a 32 KiB bound.
    char *big = (char *)kmalloc(ENV_VALUE_MAX, 0);
    TEST_ASSERT(big != NULL, "kmalloc the filler value");
    for (u32 i = 0; i < ENV_VALUE_MAX; i++) big[i] = 'x';
    for (u32 v = 0; v < 9; v++) {
        char nm[3] = { 'V', (char)('0' + v), 0 };
        u64 vid = env_create(p, nm, 2);
        TEST_ASSERT(vid != 0, "env_create filler");
        TEST_EXPECT_EQ(env_write(p, vid, 0, big, (long)ENV_VALUE_MAX),
                       (long)ENV_VALUE_MAX, "env_write filler value");
    }
    kfree(big);

    d = (char *)0x1;
    len = 99; count = 99;
    TEST_EXPECT_EQ(exec_stage_env(p, &d, &len, &count), -(int)T_E_2BIG,
        "an oversize environment is refused with E2BIG");
    TEST_ASSERT(d == NULL, "a refused projection leaks no block");

    // ...and the refusal reaches exec: the whole load fails rather than
    // silently handing the new image a truncated environment.
    size_t size = build_elf_phdrs_loaded();
    u64 entry = 0, sp = 0;
    TEST_EXPECT_EQ(exec_setup(p, exec_blob(), size, &entry, &sp), -1,
        "exec refuses rather than truncating the environment");

    drop_proc(p);
}

// P6-pouch-kernel-auxv: when no loaded segment covers the program-header
// table, exec_build_init_stack reports AT_PHDR == 0 / AT_PHNUM == 0 (a C
// runtime then skips the phdr walk — safe for a no-TLS program). build_elf
// packs segment 0 at file_offset PAGE_SIZE, so the phdrs at file offset 64
// are never within a loaded segment.
void test_exec_setup_auxv_no_phdr_segment(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/0);
    u64 entry = 0, sp = 0;
    int rc = exec_setup(p, exec_blob(), size, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_setup should succeed");

    struct Vma *sv = vma_lookup(p, EXEC_USER_STACK_BASE);
    TEST_ASSERT(sv != NULL && sv->burrow != NULL, "stack VMA + BURROW present");
    // L-4a: the stack is sparse; the frame lives in the last page.
    u8 *fb = lazy_byte(sv->burrow, EXEC_USER_STACK_SIZE - EXEC_INIT_STACK_SIZE);
    TEST_ASSERT(fb != NULL, "init-frame page populated by exec");
    u64 *w = (u64 *)fb;

    TEST_EXPECT_EQ(w[3], (u64)AT_PHDR,  "auxv still carries an AT_PHDR slot");
    TEST_EXPECT_EQ(w[4], 0ull,          "AT_PHDR == 0 (no segment covers the phdrs)");
    TEST_EXPECT_EQ(w[7], (u64)AT_PHNUM, "auxv still carries an AT_PHNUM slot");
    TEST_EXPECT_EQ(w[8], 0ull,          "AT_PHNUM == 0 when AT_PHDR is unresolved");
    // The whole phdr triple is zeroed when no segment covers the table —
    // a coherent "no phdrs" auxv (audit F1).
    TEST_EXPECT_EQ(w[6], 0ull, "AT_PHENT == 0 when AT_PHDR is unresolved");
    // The startup frame is otherwise well-formed. With the vDSO page mapped,
    // AT_ENTRY occupies w[15], the B-1b stack pair w[17] and w[19], and
    // AT_VDSO_CLOCK w[21], so AT_NULL terminates at w[23].
    TEST_EXPECT_EQ(w[0],  0ull,          "argc == 0");
    TEST_EXPECT_EQ(w[23], (u64)AT_NULL,  "auxv terminated by AT_NULL");

    drop_proc(p);
}

// =============================================================================
// #107: the bss tail of an executable segment must be instruction-coherent.
//
// A PF_X PT_LOAD whose memsz exceeds its filesz maps executable pages whose
// tail is zeroed by KP_ZERO -- but zeroing is a DATA-side write. It does not
// evict I-cache lines a prior occupant of those recycled PAs may have left, so
// a branch into the tail could fetch stale instructions instead of trapping on
// the zeros. elf_load rejects only filesz > memsz, so this shape loads; no
// binary the tree's toolchain emits has it (a scan of 794 ELFs found 794 PF_X
// segments, all memsz == filesz), but a crafted one reaches the eager path.
//
// Emulated targets model a coherent I-cache, so the stale fetch is not
// observable in-guest. What IS checkable -- and what this asserts -- is that
// the maintenance was ISSUED over the whole executable span rather than only
// the copied bytes. Same posture as the W1.5 patcher's
// `g_alt_applied == g_alt_total`: prove the work was done, not that the
// hardware misbehaved.
//
// PRECONDITION on the observable: exec_icache_last_for_test reads a global, so
// it is only meaningful while no OTHER exec can run concurrently. That holds
// because the whole kernel suite completes before joey -- the first EL0 Proc
// that spawns anything -- starts (verified in the boot log: the suite summary
// precedes joey's first line), and the suite's own spawns are sequential. A
// future change that runs tests concurrently, or spawns a Proc that itself
// execs mid-suite, breaks that and would show up here as a mismatched addr
// (a loud failure, not a silent pass) -- fix the observable, not the test.
void test_exec_setup_bss_tail_icache_synced(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // One PF_R|PF_X segment: 0x40 file bytes, two pages of memory.
    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/0x40);
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)
        (exec_blob() + sizeof(struct Elf64_Ehdr));
    ph[0].p_memsz = 0x2000;

    u64 entry = 0, sp = 0;
    int rc = exec_setup(p, exec_blob(), size, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_setup (PF_X with memsz > filesz)");

    struct Vma *seg = vma_lookup(p, 0x10000ull);
    TEST_ASSERT(seg != NULL,               "text VMA visible");
    TEST_EXPECT_EQ(seg->prot, VMA_PROT_RX, "text prot RX");
    TEST_ASSERT(seg->burrow != NULL,       "text burrow present");

    u64 want_addr = (u64)(uintptr_t)pa_to_kva(page_to_pa(seg->burrow->pages));
    u64 got_addr = 0;
    size_t got_len = 0;
    exec_icache_last_for_test(&got_addr, &got_len);

    TEST_EXPECT_EQ(got_addr, want_addr,
        "I-cache sync issued at the segment's kernel VA");
    // 0x2000, NOT 0x40. This is the assertion that goes red if the span ever
    // narrows back to the copied byte count.
    TEST_EXPECT_EQ((u64)got_len, (u64)0x2000,
        "I-cache sync covers the whole page-rounded span (bss tail included)");

    drop_proc(p);
}

// #107-audit F1 + F2: the SECOND half of #107, and the site that actually
// matters.
//
// #107 made two independent changes -- widen the span to the page-rounded
// segment, AND move the call OUT of the `filesz > 0` guard -- and the test
// above guards only the first. It builds its ELF with filesz 0x40, so
// re-nesting the sync under `if (seg->filesz > 0)` leaves both of its
// assertions true and the suite green, with a pure-bss PF_X segment (which
// elf_load accepts: it rejects only filesz > memsz) again mapped executable
// with no maintenance at all.
//
// It also drives the WRONG path. exec_setup -> exec_map_segment is the BLOB
// arm, whose only production caller is joey.c's build-time-baked init; every
// other caller is a test. The path a crafted ELF reaches from any Proc that
// can write and exec a file is exec_setup_from_spoor -> map_eager_from_file,
// and NO test read the observable after a from_spoor exec -- the two
// from_spoor tests both use filesz == memsz, so their PF_X segments take the
// file-backed arm and never call exec_make_exec_coherent at all. Reverting
// that site alone left the suite fully green.
//
// One test closes both: filesz 0 (so the sync must be ungated) through
// from_spoor (so it is map_eager_from_file's sync), with memsz 0x2000 so the
// dispatch gate routes eager -- round_up(vaddr + 0) != round_up(vaddr + 0x2000),
// so file_shareable is false. Revert-probe it BOTH ways: narrow the span ->
// the length assert fails; re-nest under filesz > 0 -> the count assert fails
// (the call never happens, so the count does not advance).
void test_exec_from_spoor_bss_only_text_icache_synced(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // One PF_R|PF_X segment: ZERO file bytes, two pages of memory -- a pure-bss
    // executable segment. Legal per elf_load (filesz <= memsz is the only
    // relation it checks) and eager-routed by the from_spoor gate.
    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/0);
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)
        (exec_blob() + sizeof(struct Elf64_Ehdr));
    ph[0].p_memsz = 0x2000;
    g_blob_dev_size = size;

    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0x107B55ull;      // distinct Image key vs any other test
    exe->qid.vers = 1;

    u64 calls0 = exec_icache_calls_for_test();

    u64 entry = 0, sp = 0;
    int rc = exec_setup_from_spoor(p, exe, size, NULL, 0, NULL, 0, 0, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_setup_from_spoor (PF_X, filesz == 0)");

    struct Vma *text = vma_lookup(p, 0x10000ull);
    TEST_ASSERT(text != NULL,              "text VMA visible");
    TEST_EXPECT_EQ(text->prot, VMA_PROT_RX, "text prot RX");
    TEST_ASSERT(text->burrow != NULL,      "text burrow present");
    // The gate must have chosen the EAGER arm -- if this is FILE-backed the
    // test is exercising the demand-page path and proves nothing about
    // map_eager_from_file.
    TEST_EXPECT_EQ((int)text->burrow->type, (int)BURROW_TYPE_ANON,
        "pure-bss PF_X segment routes EAGER (the map_eager_from_file arm)");

    // The sync HAPPENED -- this is the assertion that goes red if the call is
    // ever re-nested under `filesz > 0`, which for this segment means never.
    TEST_EXPECT_EQ(exec_icache_calls_for_test() - calls0, (u64)1,
        "one I-cache sync issued for the one PF_X segment (not gated on filesz)");

    u64 want_addr = (u64)(uintptr_t)pa_to_kva(page_to_pa(text->burrow->pages));
    u64 got_addr = 0;
    size_t got_len = 0;
    exec_icache_last_for_test(&got_addr, &got_len);
    TEST_EXPECT_EQ(got_addr, want_addr,
        "I-cache sync issued at the segment's kernel VA");
    TEST_EXPECT_EQ((u64)got_len, (u64)0x2000,
        "and covers the whole page-rounded span, with zero bytes copied");

    drop_proc(p);
    image_cache_evict_idle_for_test();
    spoor_clunk(exe);
}

// LINEAGE L-2: exec_load_into -- the DETACHED build.
//
// execve must be able to fail with the caller's image completely intact, which
// is only true if the load never touches the caller's address space. These pin
// that property at the mechanism level; the syscall-level proof is /exec-probe's
// leg A (a failed execve returns and the caller keeps running).
//
// The counters are what make this non-vacuous. A "simplification" that built
// into p->as and swapped afterwards would still load the image correctly and
// still pass a VMA-shape check -- it would just charge the wrong address space,
// silently, leaving the surviving one reporting zero RSS for the rest of the
// Proc's life. So the assertions below are as much about page_count/vma_count
// as about where the VMAs landed.
// =============================================================================

// B-1a' audit F15: a refused allocation inside the load is a resource refusal
// (-T_E_NOMEM), not a malformed binary (-1, which sys_execve_core reports as
// EINVAL); the syscall reports the one the load returns.
void test_execve_load_refuses_nomem_at_the_pool_edge(void) {
    (void)image_cache_evict_idle_for_test();      // nothing idle for the reclaim to strip
    u32 flags[2] = { PF_R | PF_X, PF_R | PF_W };
    size_t size = build_elf(flags, 2, /*filesz=*/0x1000);
    g_blob_dev_size = size;

    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0x1E2DE9ull;      // distinct Image key
    exe->qid.vers = 3;

    struct AddrSpace *nas = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(nas != NULL, "addrspace_alloc");

    const u32 room = capacity_pool_pages() - capacity_pool_charged();
    TEST_ASSERT(room > 0, "the pool has room to park");
    capacity_pool_park_for_test(room);
    u64 entry = 0, sp = 0;
    int rc = exec_load_into(nas, /*exempt=*/false, /*nsp=*/NULL, exe, size, NULL, 0,
                            NULL, 0, 0, NULL, 0, 0, &entry, &sp);
    capacity_pool_unpark_for_test(room);
    TEST_EXPECT_EQ(rc, -T_E_NOMEM, "the pool's refusal travels up as -T_E_NOMEM, not -1");

    vma_drain_in(nas);
    addrspace_unref(nas);
    spoor_clunk(exe);
}

// B-1a' audit F18: the same refusal met on the FRAME. With no populated RW
// head (filesz 0: the FILE text allocates nothing until a fault, the RW tail
// is sparse) the load's only allocation is the startup frame's pages at the
// top of the sparse stack -- refused, the frame builder answered 0 and the
// load -1 (EINVAL); the pool's edge is -T_E_NOMEM wherever it is met.
void test_execve_load_refuses_nomem_on_the_frame(void) {
    (void)image_cache_evict_idle_for_test();      // nothing idle for the reclaim to strip
    u32 flags[2] = { PF_R | PF_X, PF_R | PF_W };
    size_t size = build_elf(flags, 2, /*filesz=*/0x1000);
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + sizeof(struct Elf64_Ehdr));
    ph[1].p_filesz = 0;               // the RW segment: no populated head, nothing to allocate
    g_blob_dev_size = size;

    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0x1E2DEAull;      // distinct Image key
    exe->qid.vers = 3;

    struct AddrSpace *nas = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(nas != NULL, "addrspace_alloc");

    const u32 room = capacity_pool_pages() - capacity_pool_charged();
    TEST_ASSERT(room > 0, "the pool has room to park");
    capacity_pool_park_for_test(room);
    u64 entry = 0, sp = 0;
    int rc = exec_load_into(nas, /*exempt=*/false, /*nsp=*/NULL, exe, size, NULL, 0,
                            NULL, 0, 0, NULL, 0, 0, &entry, &sp);
    capacity_pool_unpark_for_test(room);
    TEST_EXPECT_EQ(rc, -T_E_NOMEM, "the frame's refused populate travels up as -T_E_NOMEM, not -1");
    TEST_EXPECT_EQ(sp, 0ull, "no frame");
    // CONTROL: the refusal was the frame's, not a segment's -- every mapping
    // before it is in place.
    TEST_ASSERT(vma_lookup_in(nas, 0x10000ull) != NULL, "CONTROL: the text segment is mapped");
    TEST_ASSERT(vma_lookup_in(nas, 0x20000ull) != NULL, "CONTROL: the RW segment is mapped");
    TEST_ASSERT(vma_lookup_in(nas, EXEC_USER_STACK_BASE) != NULL,
                "CONTROL: the stack is mapped -- the load reached the frame");

    vma_drain_in(nas);
    addrspace_unref(nas);
    spoor_clunk(exe);
}

void test_execve_load_into_detached(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    u32 flags[2] = { PF_R | PF_X, PF_R | PF_W };
    size_t size = build_elf(flags, 2, /*filesz=*/0x1000);
    g_blob_dev_size = size;

    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0x1E2DE7ull;      // distinct Image key
    exe->qid.vers = 3;

    struct AddrSpace *nas = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(nas != NULL, "addrspace_alloc");
    TEST_ASSERT(nas != p->as, "the target is a DIFFERENT address space");

    u64 entry = 0, sp = 0;
    int rc = exec_load_into(nas, /*exempt=*/false, /*nsp=*/NULL, exe, size, NULL, 0,
                            NULL, 0, 0, NULL, 0, 0, &entry, &sp);
    TEST_EXPECT_EQ(rc, 0, "exec_load_into into a detached address space");
    TEST_EXPECT_EQ(entry, (u64)0x10000, "entry == e_entry");

    // The image landed in the TARGET...
    TEST_ASSERT(vma_lookup_in(nas, 0x10000ull) != NULL, "text VMA in the target");
    TEST_ASSERT(vma_lookup_in(nas, 0x20000ull) != NULL, "data VMA in the target");
    TEST_ASSERT(vma_lookup_in(nas, EXEC_USER_STACK_BASE) != NULL,
                "stack VMA in the target");
    TEST_ASSERT(nas->vma_count > 0, "the target was charged its VMAs");

    // ...and the CALLER's address space is untouched. The vma_count pair is
    // what makes this non-vacuous -- a build that targeted p->as would install
    // the same VMAs and charge the same count, just on the wrong object.
    TEST_ASSERT(p->as->vmas == NULL, "the caller's VMA list is still empty");
    TEST_EXPECT_EQ((u64)p->as->vma_count, 0ull,
                   "the caller's VMA count was NOT charged");

    // NOT asserted: what either space was charged in PAGES. An image pays for what it
    // takes, the lazy pages at the populate and an executable segment whole
    // (exec.a_segment_taken_whole_is_charged, exec.stack_is_sparse).

    // The caller owns the target's teardown on every path.
    vma_drain_in(nas);
    TEST_ASSERT(nas->vmas == NULL, "drain emptied the target");
    addrspace_unref(nas);

    spoor_clunk(exe);
    drop_proc(p);
}

void test_execve_load_into_rejects_dirty(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/0x1000);
    g_blob_dev_size = size;

    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0x1E2DE8ull;
    exe->qid.vers = 3;

    struct AddrSpace *nas = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(nas != NULL, "addrspace_alloc");

    // Load once -- succeeds and leaves the target populated.
    u64 entry = 0, sp = 0;
    TEST_EXPECT_EQ(exec_load_into(nas, false, NULL, exe, size, NULL, 0, NULL, 0, 0, NULL, 0, 0,
                                  &entry, &sp),
                   0, "first load into a clean target");

    // Loading again into the SAME (now dirty) target must refuse rather than
    // overlay a second image on top of the first.
    TEST_EXPECT_EQ(exec_load_into(nas, false, NULL, exe, size, NULL, 0, NULL, 0, 0, NULL, 0, 0,
                                  &entry, &sp),
                   -1, "a second load into a dirty target is refused");

    vma_drain_in(nas);
    addrspace_unref(nas);
    spoor_clunk(exe);
    drop_proc(p);
}

void test_execve_failed_load_leaves_target_drainable(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // A well-formed ELF whose SECOND segment is unmappable. #149 changed the
    // VEHICLE, not the property: an unaligned vaddr is now legal, so the second
    // segment instead SHARES the first's page, which exec_load_into refuses
    // (the shared page would need the W+X union I-12 forbids). The first
    // segment maps before the failure, so the target is left PARTIALLY
    // populated -- exactly the state the syscall's failure arm has to clean up.
    u32 flags[2] = { PF_R | PF_X, PF_R | PF_W };
    size_t size = build_elf(flags, 2, /*filesz=*/0x1000);
    {
        // Point the second phdr into the FIRST segment's page (0x10000).
        struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)exec_blob();
        struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + eh->e_phoff);
        ph[1].p_vaddr = ph[0].p_vaddr + 0x800;
        ph[1].p_paddr = ph[1].p_vaddr;
    }
    g_blob_dev_size = size;

    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0x1E2DE9ull;
    exe->qid.vers = 3;

    struct AddrSpace *nas = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(nas != NULL, "addrspace_alloc");

    u64 entry = 0, sp = 0;
    TEST_EXPECT_EQ(exec_load_into(nas, false, NULL, exe, size, NULL, 0, NULL, 0, 0, NULL, 0, 0,
                                  &entry, &sp),
                   -(int)T_E_NOEXEC, "a mid-load failure says the image is at fault");
    TEST_ASSERT(nas->vmas != NULL, "the target really is partially populated");

    // The caller's address space never saw any of it -- which is what lets the
    // syscall return -errno to a Proc that keeps running.
    TEST_ASSERT(p->as->vmas == NULL, "the caller's VMA list is still empty");
    TEST_EXPECT_EQ((u64)p->as->vma_count, 0ull, "the caller was not charged");

    // And the partial target tears down cleanly (addrspace_unref extincts on a
    // live VMA list, so reaching the end of this test IS the assertion).
    vma_drain_in(nas);
    addrspace_unref(nas);
    spoor_clunk(exe);
    drop_proc(p);
}

// =============================================================================
// What the loader says about a file (ERRORS.md T_E_NOEXEC, operator vote 26)
// =============================================================================

// One load into its own target, torn down whatever it answered.
static int nx_load(struct Proc *nsp, size_t size, const char *name, u32 name_len,
                   const char *argv, u32 argv_len, u32 argc) {
    static u64 s_qid;
    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    if (!exe) return 1;
    exe->qid.path = 0x1E2E00ull + s_qid++;
    exe->qid.vers = 3;
    struct AddrSpace *nas = addrspace_alloc(proc_default_page_budget());
    if (!nas) {
        spoor_clunk(exe);
        return 1;
    }
    u64 entry = 0, sp = 0;
    int rc = exec_load_into(nas, false, nsp, exe, size, name, name_len,
                            argv, argv_len, argc, NULL, 0, 0, &entry, &sp);
    vma_drain_in(nas);
    addrspace_unref(nas);
    image_cache_evict_idle_for_test();
    spoor_clunk(exe);
    return rc;
}

static int nx_check(size_t size) {
    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    if (!exe) return 1;
    int rc = exec_image_check(exe, size);
    spoor_clunk(exe);
    return rc;
}

static size_t nx_good(void) {
    u32 flags[2] = { PF_R | PF_X, PF_R | PF_W };
    size_t size = build_elf(flags, 2, /*filesz=*/0x1000);
    g_blob_dev_size = size;
    g_blob_read_fail_rc = 0;
    return size;
}

static size_t nx_text(size_t len) {
    zero_blob();
    for (size_t i = 0; i < len; i++) exec_blob()[i] = 'x';
    g_blob_dev_size = len;
    return len;
}

// Each is one variable from the good image its control loads.
void test_execve_load_says_a_file_is_no_image(void) {
    int good = nx_load(NULL, nx_good(), NULL, 0, NULL, 0, 0);
    int empty = nx_load(NULL, 0, NULL, 0, NULL, 0, 0);
    int again = nx_load(NULL, nx_good(), NULL, 0, NULL, 0, 0);
    int oversized = nx_load(NULL, EXEC_FILE_MAX + 1u, NULL, 0, NULL, 0, 0);
    int script = nx_load(NULL, nx_text(8), NULL, 0, NULL, 0, 0);
    int text = nx_load(NULL, nx_text(4096), NULL, 0, NULL, 0, 0);

    size_t size = nx_good();
    ((struct Elf64_Ehdr *)exec_blob())->e_machine = 62;
    int machine = nx_load(NULL, size, NULL, 0, NULL, 0, 0);

    size = nx_good();
    g_blob_dev_size = size - PAGE_SIZE;
    int truncated = nx_load(NULL, size - PAGE_SIZE, NULL, 0, NULL, 0, 0);
    // stat said more than the file holds, so the read of a segment comes up short.
    int short_read = nx_load(NULL, size, NULL, 0, NULL, 0, 0);

    size = nx_good();
    ((struct Elf64_Phdr *)(exec_blob() + sizeof(struct Elf64_Ehdr)))[1].p_vaddr =
        EXEC_USER_STACK_TOP - PAGE_SIZE;
    int over_stack = nx_load(NULL, size, NULL, 0, NULL, 0, 0);

    TEST_EXPECT_EQ(good, 0, "control: the good image loads");
    TEST_EXPECT_EQ(again, 0, "control: and again, after the empty one");
    TEST_EXPECT_EQ(empty, -(int)T_E_NOEXEC, "an empty file");
    TEST_EXPECT_EQ(oversized, -(int)T_E_NOEXEC, "a file over the ceiling");
    TEST_EXPECT_EQ(script, -(int)T_E_NOEXEC, "a few bytes of text");
    TEST_EXPECT_EQ(text, -(int)T_E_NOEXEC, "a page of text");
    TEST_EXPECT_EQ(machine, -(int)T_E_NOEXEC, "another machine's ELF");
    TEST_EXPECT_EQ(truncated, -(int)T_E_NOEXEC, "headers that promise more than the file");
    TEST_EXPECT_EQ(short_read, -(int)T_E_NOEXEC, "a segment's read that comes up short");
    TEST_EXPECT_EQ(over_stack, -(int)T_E_NOEXEC, "a segment where the stack goes");
}

// A shell reads ENOEXEC as "run it as a script", so a read that failed must say so.
void test_execve_load_keeps_a_read_failure(void) {
    size_t size = nx_good();
    g_blob_read_fail_rc = -(long)T_E_IO;
    g_blob_read_fail_from = 0;
    int header = nx_load(NULL, size, NULL, 0, NULL, 0, 0);
    g_blob_read_fail_rc = -(long)T_E_AGAIN;
    int reason = nx_load(NULL, size, NULL, 0, NULL, 0, 0);
    g_blob_read_fail_rc = -1;
    int flat = nx_load(NULL, size, NULL, 0, NULL, 0, 0);
    // Past the header: the writable segment's file offset, which the eager arm reads.
    g_blob_read_fail_rc = -(long)T_E_IO;
    g_blob_read_fail_from = 2 * (s64)PAGE_SIZE;
    int segment = nx_load(NULL, size, NULL, 0, NULL, 0, 0);
    g_blob_read_fail_rc = 0;
    int control = nx_load(NULL, size, NULL, 0, NULL, 0, 0);
    // Text with a page of bss cannot be shared, so the other eager arm reads it.
    size = nx_good();
    struct Elf64_Phdr *text = (struct Elf64_Phdr *)(exec_blob() + sizeof(struct Elf64_Ehdr));
    text[0].p_filesz = 0x800;
    text[0].p_memsz  = 0x2000;
    int text_control = nx_load(NULL, size, NULL, 0, NULL, 0, 0);
    g_blob_read_fail_rc = -(long)T_E_IO;
    g_blob_read_fail_from = (s64)PAGE_SIZE;
    int text_segment = nx_load(NULL, size, NULL, 0, NULL, 0, 0);
    g_blob_read_fail_rc = 0;

    TEST_EXPECT_EQ(control, 0, "control: with reads working it loads");
    TEST_EXPECT_EQ(text_control, 0, "control: so does the eager text");
    TEST_EXPECT_EQ(text_segment, -(int)T_E_IO, "eager text's read failed");
    TEST_EXPECT_EQ(header, -(int)T_E_IO, "the header's read failed");
    TEST_EXPECT_EQ(reason, -(int)T_E_AGAIN, "its own reason, not a blanket EIO");
    TEST_EXPECT_EQ(flat, -(int)T_E_IO, "a Dev's flat -1 is an EIO");
    TEST_EXPECT_EQ(segment, -(int)T_E_IO, "a segment's read failed");
}

void test_execve_image_check_answers_for_the_parent(void) {
    size_t size = nx_good();
    int good = nx_check(size);
    int text = nx_check(nx_text(4096));
    int script = nx_check(nx_text(8));
    size = nx_good();
    ((struct Elf64_Ehdr *)exec_blob())->e_machine = 62;
    int machine = nx_check(size);
    size = nx_good();
    ((struct Elf64_Phdr *)(exec_blob() + sizeof(struct Elf64_Ehdr)))[1].p_type = PT_INTERP;
    int dynamic = nx_check(size);
    size = nx_good();
    ((struct Elf64_Phdr *)(exec_blob() + sizeof(struct Elf64_Ehdr)))[1].p_type = PT_DYNAMIC;
    int fixed_dynamic = nx_check(size);
    size = nx_good();
    g_blob_read_fail_rc = -(long)T_E_IO;
    g_blob_read_fail_from = 0;
    int unread = nx_check(size);
    g_blob_read_fail_rc = 0;

    TEST_EXPECT_EQ(good, 0, "control: a good image passes");
    TEST_EXPECT_EQ(text, -(int)T_E_NOEXEC, "a page of text");
    TEST_EXPECT_EQ(script, -(int)T_E_NOEXEC, "a few bytes of text");
    TEST_EXPECT_EQ(machine, -(int)T_E_NOEXEC, "another machine's ELF");
    TEST_EXPECT_EQ(dynamic, 0, "an interpreter is the child's load to resolve");
    TEST_EXPECT_EQ(fixed_dynamic, -(int)T_E_NOEXEC, "an ET_EXEC with PT_DYNAMIC has no load to go to");
    TEST_EXPECT_EQ(unread, -(int)T_E_IO, "a failed read says nothing about the file");
}

// A PT_INTERP naming `path`, inside the header prefix the loader reads.
static size_t nx_dynamic(const char *path) {
    size_t size = nx_good();
    size_t off = sizeof(struct Elf64_Ehdr) + 2u * sizeof(struct Elf64_Phdr);
    size_t len = 0;
    while (path[len]) {
        exec_blob()[off + len] = (u8)path[len];
        len++;
    }
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + sizeof(struct Elf64_Ehdr));
    ph[1].p_type   = PT_INTERP;
    ph[1].p_flags  = PF_R;
    ph[1].p_offset = off;
    ph[1].p_vaddr  = 0;
    ph[1].p_paddr  = 0;
    ph[1].p_filesz = len + 1u;
    ph[1].p_memsz  = len + 1u;
    ph[1].p_align  = 1;
    return size;
}

// What a load keeps while the file's server answers is counted on the Proc whose thread
// loads (I-32), by the smallest budget that serves it: the header's 16 KiB, and beside it
// the arguments rewritten for the interpreter, here a little over a page.
static struct { struct Proc *p; char *arg; u32 least[2], sound, left; int rc[2]; } g_xc;
#define XC_ARG 5000u

static long xc_legs(void *arg) {
    (void)arg;
    const u32 whole = g_xc.p->page_budget;
    for (u32 k = 0; k < 2; k++)
        for (u32 b = 1; b <= 16u; b++) {
            const size_t size = k == 0 ? nx_good() : nx_dynamic("/bin/hello");
            g_xc.p->page_budget = b;
            int rc = g_xc.rc[k] = k == 0 ? nx_check(size)
                                         : nx_load(g_xc.p, size, "prog", 4, g_xc.arg, XC_ARG, 1);
            g_xc.left += g_xc.p->call_pages;
            if (rc == 0) { g_xc.least[k] = b; break; }
            g_xc.sound += rc == -(int)T_E_NOMEM;
        }
    g_xc.p->page_budget = whole;
    return 0;
}

void test_exec_a_loads_memory_is_counted(void) {
    for (size_t i = 0; i < sizeof(g_xc); i++) ((u8 *)&g_xc)[i] = 0;
    struct Proc *p = g_xc.p = test_caught_proc(/*linux_pheno=*/false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    g_xc.arg = kmalloc(XC_ARG, 0);
    for (u32 i = 0; g_xc.arg && i < XC_ARG; i++) g_xc.arg[i] = i + 1u < XC_ARG ? 'a' : '\0';
    const bool rooted = g_xc.arg && test_caught_root(p);
    struct test_caught_leg leg = test_caught_run(rooted ? p : NULL, xc_legs, NULL, NULL, NULL, false);
    test_caught_proc_free(p, &leg);
    if (!leg.stranded) kfree(g_xc.arg);

    TEST_ASSERT(rooted && leg.joined, "a thread of the Proc's own, and a root");
    TEST_EXPECT_EQ(g_xc.rc[0], 0, "the spawner's look at a good image passes");
    TEST_EXPECT_EQ(g_xc.least[0], 4u, "with room for the header");
    TEST_EXPECT_EQ(g_xc.rc[1], 0, "an interpreter's load goes through");
    TEST_EXPECT_EQ(g_xc.least[1], 4u + 2u, "with room for its header and the new arguments");
    TEST_EXPECT_EQ(g_xc.sound + 2u, g_xc.least[0] + g_xc.least[1], "below that each says ENOMEM");
    TEST_EXPECT_EQ(g_xc.left, 0u, "and none stays counted");
}

// An executable segment with memory past its last file page is no shared page of the file:
// it is taken whole, and the space pays for it (I-32), for the block the buddy gives. A
// child holds the same block and pays the same. Refused, or read short, nothing stays paid.
#define UT_PAGES 9u
#define UT_CUT 4u
static bool g_ut_cut;   // that page loses its execute right, before the child is made
static u32  g_ut_back;  // what the space is given back when it detaches the segment in the end

static u32 ut_back(struct AddrSpace *as, u32 from, u32 pages) {
    struct vma_dead dead = { 0 };
    const u32 before = as->page_count;
    spin_lock(&as->lock);
    const int rc = vma_detach_range_in(as, false, current_thread()->proc,
                                       0x10000ull + (u64)from * PAGE_SIZE,
                                       (u64)pages * PAGE_SIZE, 0, &dead);
    spin_unlock(&as->lock);
    vma_dead_finish(&dead);
    return rc == 0 ? before - as->page_count : 0xffffffffu;
}

static int ut_load(u32 pages, size_t filesz, size_t there, u32 budget, u32 *paid, u32 *kid) {
    static u64 s_qid;
    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, filesz);
    ((struct Elf64_Phdr *)(exec_blob() + sizeof(struct Elf64_Ehdr)))->p_memsz =
        pages ? (u64)pages * PAGE_SIZE : filesz;
    g_blob_dev_size = there ? there : size;
    *paid = *kid = 0xffffffffu;
    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    if (!exe) return 1;
    exe->qid.path = 0x3A7E00ull + s_qid++;
    exe->qid.vers = 1;
    struct AddrSpace *nas = addrspace_alloc(budget);
    u64 entry = 0, sp = 0;
    int rc = nas ? exec_load_into(nas, false, current_thread()->proc, exe, size, "prog", 4,
                                  NULL, 0, 0, NULL, 0, 0, &entry, &sp) : 1;
    if (nas) *paid = nas->page_count;
    if (rc == 0 && g_ut_cut)
        rc = burrow_protect_in(nas, false, 0x10000ull + (u64)UT_CUT * PAGE_SIZE, PAGE_SIZE,
                               VMA_PROT_READ, false);
    struct AddrSpace *child = rc == 0 ? addrspace_clone(nas, false) : NULL;
    if (child) {
        *kid = child->page_count;
        vma_drain_in(child);
        addrspace_unref(child);
    }
    if (rc == 0 && g_ut_cut) {      // the piece above the cut goes last, and it alone gives back
        const u32 below = ut_back(nas, 0, UT_CUT + 1u);
        g_ut_back = below == 0 ? ut_back(nas, UT_CUT + 1u, pages - UT_CUT - 1u) : 0xffffffffu;
    } else {
        g_ut_back = rc == 0 ? ut_back(nas, 0, pages ? pages : 1u) : 0xffffffffu;
    }
    if (nas) {
        vma_drain_in(nas);
        addrspace_unref(nas);
    }
    image_cache_evict_idle_for_test();
    spoor_clunk(exe);
    return rc;
}

// What the child of a space pays that maps one block of three pages, never to be written,
// and one of a page: beside each other, or the second in a hole of the first.
static u32 ut_two_blocks(bool parted) {
    const u64 va = 0x40000000ull;
    struct AddrSpace *as = addrspace_alloc(proc_default_page_budget());
    struct Burrow *a = burrow_create_anon(3u * PAGE_SIZE, true), *b = burrow_create_anon(PAGE_SIZE, true);
    bool ok = as && a && b && burrow_map_in(as, true, a, va, 3u * PAGE_SIZE, VMA_PROT_READ | VMA_PROT_EXEC) == 0;
    if (ok && parted)       // an unmap takes a whole mapping: cut one out first
        ok = burrow_protect_in(as, true, va + PAGE_SIZE, PAGE_SIZE, VMA_PROT_READ, false) == 0 &&
             burrow_unmap_in(as, va + PAGE_SIZE, PAGE_SIZE) == 0;
    ok = ok && burrow_map_in(as, true, b, va + (parted ? 1u : 4u) * PAGE_SIZE, PAGE_SIZE, VMA_PROT_READ) == 0;
    struct AddrSpace *child = ok ? addrspace_clone(as, false) : NULL;
    const u32 paid = child ? child->page_count : 0;
    if (child) { vma_drain_in(child); addrspace_unref(child); }
    if (a) burrow_unref(a);
    if (b) burrow_unref(b);
    if (as) { vma_drain_in(as); addrspace_unref(as); }
    return paid;
}

void test_exec_a_segment_taken_whole_is_charged(void) {
    const u32 all = proc_default_page_budget();
    const u32 block = (u32)burrow_backing_pages((size_t)UT_PAGES * PAGE_SIZE);
    u32 with, without, kid, kid0, paid, none;
    int r0 = ut_load(0, 0x40, 0, all, &without, &kid0);
    const u32 back0 = g_ut_back;
    int r1 = ut_load(UT_PAGES, 0x40, 0, all, &with, &kid);
    TEST_EXPECT_EQ(g_ut_back, block, "a program that detaches its segment gets the block back");
    TEST_EXPECT_EQ(back0, 0u, "and for a page of the file, which it did not pay for, nothing");
    TEST_ASSERT(r0 == 0 && r1 == 0, "both images load");
    TEST_ASSERT(block > UT_PAGES, "the buddy gives more than was asked for");
    TEST_EXPECT_EQ(with, without + block, "the space pays for the block, and a file's page for none");
    TEST_ASSERT(kid0 <= without && kid >= block && kid - kid0 == block, "and so does a child's");
    g_ut_cut = true;
    u32 cut = 0;
    int r2 = ut_load(UT_PAGES, 0x40, 0, all, &paid, &cut);
    g_ut_cut = false;
    TEST_ASSERT(r2 == 0 && cut == kid, "once, however many pieces a protect has cut it into");
    TEST_EXPECT_EQ(g_ut_back, block, "and gets it back once");
    u32 rx[1] = { PF_R | PF_X };
    size_t size = build_elf(rx, 1, 0x40);       // the same, loaded from memory
    ((struct Elf64_Phdr *)(exec_blob() + sizeof(struct Elf64_Ehdr)))->p_memsz = UT_PAGES * PAGE_SIZE;
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 entry = 0, sp = 0;
    int r3 = exec_setup(p, exec_blob(), size, &entry, &sp);
    const u32 back3 = r3 == 0 ? ut_back(p->as, 0, UT_PAGES) : 0;
    drop_proc(p);
    TEST_ASSERT(r3 == 0, "the image loads from memory");
    TEST_EXPECT_EQ(back3, block, "and its segment's block goes back like the file's");
    const u32 beside = ut_two_blocks(false), parted = ut_two_blocks(true);
    TEST_ASSERT(beside >= (u32)burrow_backing_pages(3u * PAGE_SIZE) + 1u, "two blocks are paid for");
    TEST_EXPECT_EQ(parted, beside, "each once, also when one lies between the other's pieces");
    TEST_EXPECT_EQ(ut_load(UT_PAGES, 0x40, 0, block - 1u, &paid, &none), -(int)T_E_NOMEM,
                   "a budget a page short of the block refuses the image");
    TEST_EXPECT_EQ(paid, 0u, "with nothing paid");
    TEST_ASSERT(ut_load(UT_PAGES, 0x40, (size_t)PAGE_SIZE + 0x40u - 1u, all,
                        &paid, &none) != 0, "a file shorter than its segment does not load");
    TEST_EXPECT_EQ(paid, 0u, "and what the segment had paid went back");
}

// execve(2): ENOENT for "the file or a script or ELF interpreter does not exist". The
// interpreter's walk says why, and only a file that is at fault reads ENOEXEC.
void test_execve_interpreter_says_why(void) {
    struct Proc *self = current_thread()->proc;
    size_t size = nx_dynamic("/no-such-interp");
    int missing = nx_load(self, size, "prog", 4, NULL, 0, 0);
    int nameless = nx_load(self, size, NULL, 0, NULL, 0, 0);
    int no_namespace = nx_load(NULL, size, "prog", 4, NULL, 0, 0);

    size = nx_dynamic("/bin/hello");
    char *s_big = kmalloc(SYS_SPAWN_ARGV_DATA_MAX, 0);   // not a static: the image's L3 window
    TEST_ASSERT(s_big != NULL, "kmalloc the ceiling-sized argv");
    for (u32 i = 0; i + 1u < SYS_SPAWN_ARGV_DATA_MAX; i++) s_big[i] = 'a';
    s_big[SYS_SPAWN_ARGV_DATA_MAX - 1u] = '\0';
    int no_room = nx_load(self, size, "prog", 4, s_big, SYS_SPAWN_ARGV_DATA_MAX, 1u);
    kfree(s_big);

    TEST_EXPECT_EQ(missing, -(int)T_E_NOENT, "an interpreter that is not there: ENOENT");
    TEST_EXPECT_EQ(nameless, -(int)T_E_NOEXEC, "an entry with no name for the program");
    TEST_EXPECT_EQ(no_namespace, -(int)T_E_NOEXEC, "no namespace to resolve it in");
    TEST_EXPECT_EQ(no_room, -(int)T_E_2BIG, "a rewritten argv that does not fit: E2BIG");

    // The rewrite refused for want of memory, which is no reason to split the argv.
    size = nx_dynamic("/bin/hello");
    exec_interp_argv_refuse_for_test(true);
    int no_block = nx_load(self, size, "prog", 4, NULL, 0, 0);
    exec_interp_argv_refuse_for_test(false);
    TEST_EXPECT_EQ(no_block, -(int)T_E_NOMEM, "a rewrite with no memory for its block: ENOMEM");

    // An interpreter that resolves and is itself dynamic: the resolver's last word on
    // a success must not be what the load answers. This image has one if the sysroot
    // has a libc.so; the sabotage that drops the reset proves the leg ran on it.
    static const char dyn[] = "/bin/pouch-hello-dlopen";
    size_t dsz = 0;
    int derr = 0;
    struct Spoor *dq = exec_resolve_interp(self, dyn, sizeof(dyn) - 1u, &dsz, &derr);
    if (dq) {
        spoor_clunk(dq);
        size = nx_dynamic(dyn);
        TEST_EXPECT_EQ(nx_load(self, size, "prog", 4, NULL, 0, 0), -(int)T_E_LIBBAD,
                       "an interpreter that is itself dynamic is no image for this job");
    }

    // An interpreter that resolves and is no image. A shell runs ENOEXEC as a script, and
    // this program is not at fault.
    static const char notelf[] = "/bin/exec-notelf";
    struct Spoor *nq = exec_resolve_interp(self, notelf, sizeof(notelf) - 1u, &dsz, &derr);
    TEST_ASSERT(nq != NULL, "CONTROL: a text file resolves");
    spoor_clunk(nq);
    size = nx_dynamic(notelf);
    TEST_EXPECT_EQ(nx_load(self, size, "prog", 4, NULL, 0, 0), -(int)T_E_LIBBAD,
                   "an interpreter that is text");

    static const char empty[] = "/bin/exec-empty";
    derr = 0;
    struct Spoor *eq = exec_resolve_interp(self, empty, sizeof(empty) - 1u, &dsz, &derr);
    TEST_ASSERT(eq == NULL, "CONTROL: an empty file stops at its resolve");
    TEST_EXPECT_EQ(derr, (int)T_E_NOEXEC, "an empty file: the resolver says no image");
    size = nx_dynamic(empty);
    TEST_EXPECT_EQ(nx_load(self, size, "prog", 4, NULL, 0, 0), -(int)T_E_LIBBAD,
                   "an interpreter that is empty");
}

// A refused Vma is the kernel's shortage and no fault of the file's, and a shell runs
// a file at fault as a script. The argument checks stay the caller's.
void test_execve_load_says_nomem_on_a_refused_vma(void) {
    struct Proc *self = current_thread()->proc;
    size_t size = nx_good();
    TEST_EXPECT_EQ(nx_load(self, size, "prog", 4, NULL, 0, 0), 0, "CONTROL: the image loads");
    vma_refuse_alloc_for_test(true);
    int refused = nx_load(self, size, "prog", 4, NULL, 0, 0);
    vma_refuse_alloc_for_test(false);
    TEST_EXPECT_EQ(refused, -(int)T_E_NOMEM, "no Vma for a segment: ENOMEM, never ENOEXEC");

    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    struct Burrow *b = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(b != NULL, "burrow_create_anon");
    u64 va = 0x10000000ull;
    u32 wx = VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC;
    int wx_open = burrow_map(p, b, va, PAGE_SIZE, wx);
    vma_refuse_alloc_for_test(true);
    int wx_refusing = burrow_map(p, b, va, PAGE_SIZE, wx);
    int map_refused = burrow_map(p, b, va, PAGE_SIZE, VMA_PROT_READ);
    vma_refuse_alloc_for_test(false);
    burrow_unref(b);
    drop_proc(p);
    TEST_EXPECT_EQ(wx_open, -1, "W+X is the caller's doing");
    TEST_EXPECT_EQ(wx_refusing, -1, "W+X is the caller's doing, with the slab refusing too");
    TEST_EXPECT_EQ(map_refused, -(int)T_E_NOMEM, "a map the slab refused says so");
}

// A well-formed image the kernel refuses by policy may not run, which is not the same as being
// no image. Each leg is one field from a control that loads, and the program's and the
// interpreter's read alike.
void test_execve_policy_refusal_says_eacces(void) {
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + sizeof(struct Elf64_Ehdr));

    size_t size = nx_good();
    ph[1].p_flags = PF_R | PF_W | PF_X;
    int wx = nx_load(NULL, size, NULL, 0, NULL, 0, 0);
    int wx_look = nx_check(size);

    size = nx_good();
    ph[1].p_type = PT_GNU_STACK;
    ph[1].p_flags = PF_R | PF_W;
    int nx_stack = nx_load(NULL, size, NULL, 0, NULL, 0, 0);
    int nx_stack_look = nx_check(size);
    ph[1].p_flags = PF_R | PF_X;
    int x_stack = nx_load(NULL, size, NULL, 0, NULL, 0, 0);
    int x_stack_look = nx_check(size);
    // What a linker's -z execstack writes. The type-blind W^X check takes it first, so this
    // is a different refusal with the same answer.
    ph[1].p_flags = PF_R | PF_W | PF_X;
    int rwx_stack = nx_load(NULL, size, NULL, 0, NULL, 0, 0);
    int rwx_stack_look = nx_check(size);

    size = nx_dynamic("/bin/exec-wx");
    int interp_wx = nx_load(current_thread()->proc, size, "prog", 4, NULL, 0, 0);

    TEST_EXPECT_EQ(wx, -(int)T_E_ACCES, "a W+X segment: EACCES");
    TEST_EXPECT_EQ(wx_look, -(int)T_E_ACCES, "the parent's look, a W+X segment: EACCES");
    TEST_EXPECT_EQ(nx_stack, 0, "CONTROL: a stack that does not execute loads");
    TEST_EXPECT_EQ(nx_stack_look, 0, "CONTROL: and passes the parent's look");
    TEST_EXPECT_EQ(x_stack, -(int)T_E_ACCES, "an executable stack: EACCES");
    TEST_EXPECT_EQ(x_stack_look, -(int)T_E_ACCES, "the parent's look, an executable stack: EACCES");
    TEST_EXPECT_EQ(rwx_stack, -(int)T_E_ACCES, "a linker's executable stack: EACCES");
    TEST_EXPECT_EQ(rwx_stack_look, -(int)T_E_ACCES, "the parent's look, a linker's executable stack: EACCES");
    TEST_EXPECT_EQ(interp_wx, -(int)T_E_ACCES, "an interpreter the rule refuses: EACCES");
}

// The boot blob's path says the same. Its first Vma is a segment's, so that map meets the
// refusal.
void test_exec_setup_says_nomem_on_a_refused_vma(void) {
    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/0);
    u64 entry = 0, sp = 0;

    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    vma_refuse_alloc_for_test(true);
    int refused = exec_setup(p, exec_blob(), size, &entry, &sp);
    vma_refuse_alloc_for_test(false);
    drop_proc(p);
    TEST_EXPECT_EQ(refused, -(int)T_E_NOMEM, "no Vma for a segment: ENOMEM, not the flat -1");

    struct Proc *q = make_proc();
    TEST_ASSERT(q != NULL, "proc_alloc");
    int ok = exec_setup(q, exec_blob(), size, &entry, &sp);
    drop_proc(q);
    TEST_EXPECT_EQ(ok, 0, "CONTROL: with the slab open, the same image loads");
}

// =============================================================================
// A native exec of a dynamic Linux binary is refused, AND its diagnostic runs
// =============================================================================

// Closes the exec_say coverage gap the extinction round (5de6093f F2) named --
// but the round's premise was half wrong. It claimed BOTH exec_report_fail and
// exec_say were "compile-verified and never executed" because "no boot log
// contains an exec: line". exec_report_fail is in fact covered: the drainable
// test above drives a W+X-union failure and emits a real exec: line, and has
// since 2026-08-01 (e47bfa31), 17 days before the round. exec_say alone was
// genuinely never run -- the dynamic-Linux-binary / dynamic-PT_INTERP rejects
// in exec_load_body had no test and appear in no boot log.
//
// The reject path: an ELF carrying PT_INTERP makes elf_load return
// ELF_LOAD_HAS_INTERP, and when the interp names a Linux loader (brand_contains
// "ld-musl") elf_brand_hint answers LINUX_LIKELY, so exec_load_body's native
// arm calls exec_say and fails the load. The behaviour (dynamic binary refused)
// is worth a regression on its own; running exec_say is the #244-class value --
// a diagnostic whose only prior witness was that it compiled.
//
// A unit test cannot read the console ring, so this asserts the BEHAVIOUR (the
// reject) and, by reaching the branch at all, proves exec_say executes without
// faulting. It does not assert the emitted string.
void test_exec_native_rejects_dynamic_linux(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // Two phdrs: a valid PT_LOAD, then a PT_INTERP naming a musl loader. The
    // interp string sits at phdr[1].p_offset (build_elf packs it at 0x2000 --
    // inside the EXEC_ELF_HEADER_MAX=16 KiB header read, so elf_brand_hint sees
    // it).
    u32 flags[2] = { PF_R | PF_X, PF_R };
    size_t size = build_elf(flags, 2, /*filesz=*/0x1000);
    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)exec_blob();
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + eh->e_phoff);

    static const char kInterp[] = "/lib/ld-musl-aarch64.so.1";
    ph[1].p_type   = PT_INTERP;
    ph[1].p_flags  = PF_R;
    // p_offset was set to PAGE_SIZE*2 by build_elf; write the interp there.
    for (size_t i = 0; i < sizeof(kInterp); i++)
        exec_blob()[ph[1].p_offset + i] = (u8)kInterp[i];
    ph[1].p_filesz = sizeof(kInterp);   // includes the NUL
    ph[1].p_memsz  = 0;                  // PT_INTERP is not loaded

    g_blob_dev_size = size;
    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0x1D7A11ull;
    exe->qid.vers = 1;

    struct AddrSpace *nas = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(nas != NULL, "addrspace_alloc");

    u64 entry = 0, sp = 0;
    // The native exec rejects the dynamic binary (elf_load HAS_INTERP), and on
    // the way out exec_say runs the LINUX_LIKELY diagnostic. Reaching this
    // assertion means exec_say did not fault.
    TEST_EXPECT_EQ(exec_load_into(nas, false, NULL, exe, size, NULL, 0, NULL, 0, 0, NULL, 0, 0,
                                  &entry, &sp),
                   -(int)T_E_NOEXEC, "a dynamic Linux binary is refused by a native exec");
    // Nothing was published into the address space.
    TEST_EXPECT_EQ((u64)nas->vma_count, 0ull, "no segment mapped on the reject");

    vma_drain_in(nas);
    addrspace_unref(nas);
    spoor_clunk(exe);
    drop_proc(p);
}

// =============================================================================
// Design D (VIVARIUM 13.10.4): the execve re-decision's three legs (A, B, C).
// =============================================================================

// Leg B -- a FAILED load leaves the Proc's phenotype untouched. execve stores
// the decided phenotype only in proc_exec_replace's infallible commit region, so
// a failed exec_load_into returns the caller to its old image with its old ABI;
// the loader never writes the field. The fixture is a PT_INTERP binary loaded
// with no program name, which fails in the rewrite's "needs the program's own
// name" branch (the one the nameless register-variant spawn entries reach,
// 13.10.6) -- under either field value, since B-1d took the phenotype out of the
// load. Both field values are driven, so a loader that reset the field to either
// one would fail the other leg.
void test_exec_load_failure_leaves_phenotype(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_ASSERT(p->phenotype == PHENO_NATIVE, "pre: a fresh Proc is native");

    u32 flags[2] = { PF_R | PF_X, PF_R };
    size_t size = build_elf(flags, 2, /*filesz=*/0x1000);
    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)exec_blob();
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + eh->e_phoff);
    static const char kInterp[] = "/lib/ld-musl-aarch64.so.1";
    ph[1].p_type   = PT_INTERP;
    ph[1].p_flags  = PF_R;
    for (size_t i = 0; i < sizeof(kInterp); i++)
        exec_blob()[ph[1].p_offset + i] = (u8)kInterp[i];
    ph[1].p_filesz = sizeof(kInterp);
    ph[1].p_memsz  = 0;
    g_blob_dev_size = size;
    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0x1D7A12ull;
    exe->qid.vers = 1;

    struct AddrSpace *nas = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(nas != NULL, "addrspace_alloc");
    u64 entry = 0, sp = 0;

    int rc_native = exec_load_into(nas, false, p, exe, size, NULL, 0,
                                   NULL, 0, 0, NULL, 0, 0, &entry, &sp);
    u32 after_native = p->phenotype;
    u64 vmas = (u64)nas->vma_count;
    p->phenotype = PHENO_LINUX;
    int rc_linux = exec_load_into(nas, false, p, exe, size, NULL, 0,
                                  NULL, 0, 0, NULL, 0, 0, &entry, &sp);
    u32 after_linux = p->phenotype;
    p->phenotype = PHENO_NATIVE;

    vma_drain_in(nas);
    addrspace_unref(nas);
    spoor_clunk(exe);
    drop_proc(p);

    TEST_EXPECT_EQ(rc_native, -(int)T_E_NOEXEC,
        "a nameless PT_INTERP load refuses (the rewrite needs the program's own name)");
    TEST_EXPECT_EQ(vmas, 0ull, "no segment mapped on the refusal");
    TEST_EXPECT_EQ(rc_linux, -(int)T_E_NOEXEC, "and refuses the same way whatever the field reads");
    TEST_ASSERT(after_native == PHENO_NATIVE,
        "Leg B: a FAILED load leaves a NATIVE field NATIVE");
    TEST_ASSERT(after_linux == PHENO_LINUX,
        "Leg B: a FAILED load leaves a LINUX field LINUX");
}

// Leg A -- the phenotype-conditional exec signal reset follows the DECIDED
// phenotype (the parameter), never the field. Set the FIELD to one ABI and
// pass the OTHER: the arm that runs is the parameter's. The observable is the
// note mask: the native arm clears it (Plan 9), the Linux arm keeps it (POSIX
// "the signal mask is inherited"). Read the field instead and a Linux git
// exec'ing the native nora keeps git's blocked-note mask across the exec.
// The hook must also never write the field itself (only the commit does).
void test_exec_reset_follows_decided_phenotype(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    static struct Thread th;            // BSS-zeroed; a fake execing thread
    th.magic = THREAD_MAGIC;
    th.proc  = p;

    // (field LINUX, decided NATIVE): the Linux->native exec, the C2 editor path.
    p->phenotype = PHENO_LINUX;
    th.note_mask = 0xFu;
    proc_exec_drop_image_state_for_test(p, &th, PHENO_NATIVE);
    u64 mask_l2n  = th.note_mask;
    u32 field_l2n = p->phenotype;

    // (field NATIVE, decided LINUX): the native->Linux exec.
    p->phenotype = PHENO_NATIVE;
    th.note_mask = 0xFu;
    proc_exec_drop_image_state_for_test(p, &th, PHENO_LINUX);
    u64 mask_n2l  = th.note_mask;
    u32 field_n2l = p->phenotype;

    // Controls: field == decided, both ways.
    p->phenotype = PHENO_NATIVE; th.note_mask = 0xFu;
    proc_exec_drop_image_state_for_test(p, &th, PHENO_NATIVE);
    u64 mask_nn = th.note_mask;
    p->phenotype = PHENO_LINUX;  th.note_mask = 0xFu;
    proc_exec_drop_image_state_for_test(p, &th, PHENO_LINUX);
    u64 mask_ll = th.note_mask;

    // Design D audit F1 (the constructed-states sweep): the self-managing-
    // notes mark is the OLD image's; exec clears it in BOTH arms. Positive
    // control first -- the mark reads back set before each hook -- so "false
    // after" cannot be satisfied by a setter that never set it.
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_SELF_MANAGING_NOTES, __ATOMIC_RELAXED);
    bool sm_before_linux = proc_is_self_managing_notes(p);
    proc_exec_drop_image_state_for_test(p, &th, PHENO_LINUX);
    bool sm_after_linux = proc_is_self_managing_notes(p);
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_SELF_MANAGING_NOTES, __ATOMIC_RELAXED);
    bool sm_before_native = proc_is_self_managing_notes(p);
    proc_exec_drop_image_state_for_test(p, &th, PHENO_NATIVE);
    bool sm_after_native = proc_is_self_managing_notes(p);

    // signal7 audit round 2 F3: the frozen-console mark (cons.c) is the OLD
    // image's read; carried across exec, the new image's first console read
    // would wait for a slot the single-reader guard should refuse it.
    th.cons_frozen_unwound = true;
    proc_exec_drop_image_state_for_test(p, &th, PHENO_LINUX);
    bool cfu_after_linux = th.cons_frozen_unwound;
    th.cons_frozen_unwound = true;
    proc_exec_drop_image_state_for_test(p, &th, PHENO_NATIVE);
    bool cfu_after_native = th.cons_frozen_unwound;

    th.proc = NULL;                     // the static outlives proc_free
    drop_proc(p);

    TEST_EXPECT_EQ(mask_l2n, 0ull,
        "Leg A: field LINUX + decided NATIVE -> the NATIVE arm runs (mask cleared)");
    TEST_ASSERT(field_l2n == PHENO_LINUX,
        "the reset never writes the field (only the commit does)");
    TEST_EXPECT_EQ(mask_n2l, 0xFull,
        "Leg A: field NATIVE + decided LINUX -> the LINUX arm runs (mask kept)");
    TEST_ASSERT(field_n2l == PHENO_NATIVE,
        "the reset never writes the field (only the commit does)");
    TEST_EXPECT_EQ(mask_nn, 0ull,  "CONTROL: native/native clears");
    TEST_EXPECT_EQ(mask_ll, 0xFull, "CONTROL: linux/linux keeps");
    TEST_ASSERT(sm_before_linux && sm_before_native,
        "CONTROL: the self-managing mark reads set before each exec");
    TEST_ASSERT(!sm_after_linux,
        "F1: exec into a LINUX image clears the self-managing mark "
        "(a Linux image carrying it has its delivery switched off)");
    TEST_ASSERT(!sm_after_native,
        "F1: exec into a NATIVE image clears it too (the mark is the image's)");
    TEST_ASSERT(!cfu_after_linux,
        "exec into a LINUX image clears the frozen-console mark");
    TEST_ASSERT(!cfu_after_native,
        "exec into a NATIVE image clears the frozen-console mark");
}

// B-1d (ARCH 6.5 "Dynamic loading"; DISTRO D-4 amended): the PT_INTERP rewrite
// runs for every exec that has a namespace, whatever phenotype the resolving
// Proc carries. The fixture is Design D's Leg C one (audit F3): a PT_INTERP
// naming `/bin/hello` -- the static native ramfs binary kproc resolves -- loaded
// with nsp = kproc, whose field is native. Before B-1d a native load refused
// it; now it loads the interpreter. The CONTROL is the same fixture with no
// namespace, which disables the rewrite, so a pass cannot come from a loader
// that ignores PT_INTERP altogether.
void test_exec_interp_dispatch_every_phenotype(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "current thread has Proc");
    struct Proc *kp = t->proc;
    TEST_ASSERT(kp->phenotype == PHENO_NATIVE, "pre: the resolving Proc's field is native");

    u32 flags[2] = { PF_R | PF_X, PF_R };
    size_t size = build_elf(flags, 2, /*filesz=*/0x1000);
    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)exec_blob();
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + eh->e_phoff);
    static const char kInterp[] = "/bin/hello";
    ph[1].p_type   = PT_INTERP;
    ph[1].p_flags  = PF_R;
    for (size_t i = 0; i < sizeof(kInterp); i++)
        exec_blob()[ph[1].p_offset + i] = (u8)kInterp[i];
    ph[1].p_filesz = sizeof(kInterp);
    ph[1].p_memsz  = 0;
    g_blob_dev_size = size;
    struct Spoor *exe = spoor_alloc(&g_blob_dev);
    TEST_ASSERT(exe != NULL, "spoor_alloc");
    exe->qid.path = 0x1D7A13ull;
    exe->qid.vers = 1;

    struct AddrSpace *nas = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(nas != NULL, "addrspace_alloc");
    u64 entry = 0, sp = 0;
    int rc = exec_load_into(nas, false, kp, exe, size, "x", 1,
                            NULL, 0, 0, NULL, 0, 0, &entry, &sp);
    u64 entry_ns = entry;
    u64 vmas_ns  = (u64)nas->vma_count;
    u32 field    = kp->phenotype;
    vma_drain_in(nas);
    addrspace_unref(nas);

    // CONTROL: no namespace, so no rewrite.
    nas = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(nas != NULL, "addrspace_alloc (control)");
    entry = 0; sp = 0;
    int rc_nons = exec_load_into(nas, false, NULL, exe, size, "x", 1,
                                 NULL, 0, 0, NULL, 0, 0, &entry, &sp);
    u64 vmas_nons = (u64)nas->vma_count;
    vma_drain_in(nas);
    addrspace_unref(nas);
    spoor_clunk(exe);

    TEST_EXPECT_EQ(rc, 0,
        "B-1d: a native Proc's load of a PT_INTERP binary loads the interpreter");
    TEST_ASSERT(entry_ns != 0, "the loaded image has an entry (the interpreter's)");
    TEST_ASSERT(vmas_ns > 0, "the interpreter's segments were mapped");
    TEST_EXPECT_EQ(rc_nons, -(int)T_E_NOEXEC,
        "CONTROL: with no namespace the rewrite is disabled and the binary refuses");
    TEST_EXPECT_EQ(vmas_nons, 0ull, "no segment mapped on the refusal");
    TEST_ASSERT(field == PHENO_NATIVE,
        "Leg B: the loader never writes the field (only execve's commit does)");
}

// =============================================================================
// LINEAGE L-4a: exec's private writable backing is SPARSE
// =============================================================================

// The regression for #130. corvus's RW PT_LOAD is FileSiz 128 B / MemSiz 24 MiB
// (essentially all .bss) and map_eager_from_file sized the allocation by MEMSZ,
// so every corvus exec allocated AND zeroed a 32 MiB order-13 block for 128 bytes
// of data. The same shape at test scale: assert the Burrow RESERVES the whole
// memsz but only the file-backed head is RESIDENT.
//
// Revert-probe: restoring burrow_create_anon here fails BOTH the type assertion
// and the resident-count one (burrow_lazy_resident_count answers 0 for a Burrow
// that is not ANON_LAZY, so the eager path cannot accidentally satisfy it).
void test_exec_writable_segment_is_sparse(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // One RW segment: 64 bytes of file data behind 4 MiB of memsz.
    u32 flags[1] = { PF_R | PF_W };
    size_t size = build_elf(flags, 1, /*filesz=*/64);
    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)exec_blob();
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(exec_blob() + eh->e_phoff);
    const u64 memsz = 4ull * 1024 * 1024;
    ph[0].p_memsz = memsz;
    for (size_t i = 0; i < 64; i++) exec_blob()[PAGE_SIZE + i] = (u8)(i ^ 0xA5);

    u64 entry = 0, sp = 0;
    TEST_EXPECT_EQ(exec_setup(p, exec_blob(), size, &entry, &sp), 0,
        "exec_setup with a large-bss writable segment");

    struct Vma *vma = vma_lookup(p, 0x10000ull);
    TEST_ASSERT(vma != NULL && vma->burrow != NULL, "data VMA + Burrow");
    TEST_EXPECT_EQ((int)vma->burrow->type, (int)BURROW_TYPE_ANON_LAZY,
        "the writable segment is backed by a SPARSE Burrow");

    // It RESERVES every memsz page ...
    TEST_EXPECT_EQ((u64)vma->burrow->page_count, memsz / PAGE_SIZE,
        "the Burrow reserves the whole memsz (1024 pages)");
    // ... but only the file-backed head is RESIDENT. This is the assertion the
    // eager path structurally cannot satisfy -- it allocated all 1024 up front.
    TEST_EXPECT_EQ((u64)burrow_lazy_resident_count(vma->burrow), 1ull,
        "only the file-backed page is resident; the bss tail costs nothing");

    // The bytes still landed, and the resident page's tail past filesz is zero --
    // so "sparse" changed WHEN a page is allocated, never WHAT it reads as.
    u8 *b = lazy_byte(vma->burrow, 0);
    TEST_ASSERT(b != NULL, "the file-backed page is populated");
    for (size_t i = 0; i < 64; i++)
        TEST_EXPECT_EQ((u64)b[i], (u64)(u8)(i ^ 0xA5), "file byte preserved");
    TEST_EXPECT_EQ((u64)b[64], 0ull, "the page's tail past filesz reads zero");

    // I-32: exec-image pages are now on the page axis (they were uncharged while
    // eager). Exactly two DATA pages: this segment's file-backed page, and the
    // one page the argv/auxv frame occupies at the top of the stack. The vDSO is
    // mapped from a kernel-owned Burrow and charges nothing. B-1a': the pagemap's
    // nodes are charged where the data is, so the figure is data + nodes -- this
    // segment's 1024-slot map holds its page under a root and a leaf (2), and so
    // does the stack's 2048-slot map (8 MiB since B-1b; the 1 MiB stack's 256
    // slots sat under one node); the count is read from the maps rather than
    // restated, so the claim stays "data + exactly the nodes".
    struct Vma *stk = vma_lookup(p, EXEC_USER_STACK_BASE);
    TEST_ASSERT(stk != NULL && stk->burrow != NULL, "stack VMA + Burrow");
    TEST_EXPECT_EQ((u64)pagemap_node_count(&vma->burrow->pm), 2ull, "root + leaf for the segment");
    TEST_EXPECT_EQ((u64)pagemap_node_count(&stk->burrow->pm), 2ull, "root + leaf for the stack");
    TEST_EXPECT_EQ((u64)p->as->page_count,
                   2ull + pagemap_node_count(&vma->burrow->pm) + pagemap_node_count(&stk->burrow->pm),
        "charged exactly the pages exec made resident (data 1 + stack frame 1) plus their nodes");

    drop_proc(p);
}

// The stack half (#49): 8 MiB reserved (1 MiB until B-1b), only the frame's page
// resident. Every exec used to allocate and zero all 256 pages whether or not the program descended
// that far; now the stack grows downward by demand-zero fault, the Linux model.
void test_exec_stack_is_sparse(void) {
    struct Proc *p = make_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    u32 flags[1] = { PF_R | PF_X };
    size_t size = build_elf(flags, 1, /*filesz=*/16);
    u64 entry = 0, sp = 0;
    TEST_EXPECT_EQ(exec_setup(p, exec_blob(), size, &entry, &sp), 0, "exec_setup");

    struct Vma *sv = vma_lookup(p, EXEC_USER_STACK_BASE);
    TEST_ASSERT(sv != NULL && sv->burrow != NULL, "stack VMA + Burrow");
    TEST_EXPECT_EQ((int)sv->burrow->type, (int)BURROW_TYPE_ANON_LAZY,
        "the user stack is backed by a SPARSE Burrow");
    TEST_EXPECT_EQ((u64)sv->burrow->page_count,
                   (u64)(EXEC_USER_STACK_SIZE / PAGE_SIZE),
        "the stack reserves its full 8 MiB (2048 pages)");
    TEST_EXPECT_EQ((u64)burrow_lazy_resident_count(sv->burrow), 1ull,
        "only the argv/auxv frame's page is resident; the other 2047 demand-zero");

    // A PF_X segment stays EAGER (seg_may_be_sparse: nothing executable may arrive
    // through the demand-zero arm, which does no I-cache maintenance), and is paid for
    // whole.
    struct Vma *tv = vma_lookup(p, 0x10000ull);
    TEST_ASSERT(tv != NULL && tv->burrow != NULL, "text VMA + Burrow");
    TEST_EXPECT_EQ((int)tv->burrow->type, (int)BURROW_TYPE_ANON,
        "an executable segment stays EAGER (the I-cache reason)");
    // B-1a': plus the nodes the stack's map holds it under -- a root and a leaf
    // for 2048 slots (B-1b; one node for the 1 MiB stack's 256).
    TEST_EXPECT_EQ((u64)pagemap_node_count(&sv->burrow->pm), 2ull, "root + leaf for the stack");
    TEST_EXPECT_EQ((u64)p->as->page_count, 1ull + pagemap_node_count(&sv->burrow->pm) +
                                               burrow_backing_pages(tv->burrow->size),
        "the stack frame's page is charged, its nodes, and the text");

    drop_proc(p);
}

// ---------------------------------------------------------------------------
// exec.interp_argv_shape -- DISTRO D-4.
//
// The block exec_interp_argv builds is the whole of the D-4 ABI toward the
// interpreter, and it is asserted BYTE FOR BYTE rather than by shape, for two
// reasons that pull the same way:
//
//   1. exec_build_init_stack EXTINCTS when the NUL count disagrees with argc.
//      An off-by-one in the slot arithmetic is therefore a dead kernel, not a
//      failed exec, and no in-guest gate can survive to report it.
//   2. This is the ONLY place the `--argv0` claim is discriminable. In a
//      container, a caller's argv[0] always equals the path it resolved -- the
//      shells pass the word they typed -- so the gate cannot tell "argv[0] was
//      carried" from "the path happened to be the same string". Here the two
//      are deliberately DIFFERENT strings.
// ---------------------------------------------------------------------------

// Compare `blob` against `n` expected strings laid out back-to-back, each
// NUL-terminated. Returns the index of the first slot that differs, or -1.
static int argv_blob_differs_at(const char *blob, u32 blob_len,
                                const char *const *want, u32 n) {
    u32 off = 0;
    for (u32 i = 0; i < n; i++) {
        u32 j = 0;
        for (;;) {
            if (off + j >= blob_len) return (int)i;      // ran off the end
            char b = blob[off + j];
            char w = want[i][j];
            if (b != w) return (int)i;
            if (b == '\0') break;
            j++;
        }
        off += j + 1;
    }
    return (off == blob_len) ? -1 : (int)n;              // trailing junk
}

void test_exec_interp_argv_shape(void) {
    static const char INTERP[] = "/lib/ld-musl-aarch64.so.1";
    u32 len = 0, n = 0;

    // (1) THE DISCRIMINATING CASE: argv[0] is NOT the path. A busybox applet
    // invoked as `ls` out of `/bin/busybox` is exactly this, and it is the
    // shape that separates --argv0 from handing over the path alone.
    {
        static const char argv[] = "ls\0-l";             // argc 2
        char *b = exec_interp_argv(INTERP, sizeof(INTERP) - 1,
                                   "/bin/busybox", 12,
                                   argv, sizeof(argv), 2, &len, &n, NULL);
        TEST_ASSERT(b != NULL, "the rewrite builds");
        static const char *want[] = { INTERP, "--argv0", "ls", "--",
                                      "/bin/busybox", "-l" };
        TEST_EXPECT_EQ(argv_blob_differs_at(b, len, want, 6), -1,
            "argv0 travels in --argv0 while the PATH stays the program slot");
        TEST_EXPECT_EQ((u64)n, 6ull, "argc + 4");
        proc_call_free(current_thread()->proc, b, len);
    }

    // (2) The frame builder's contract, stated as its own assertion: exactly
    // `n` NULs, and the last byte is one. This is the extinction above.
    {
        static const char argv[] = "sh\0-c\0echo hi";     // argc 3
        char *b = exec_interp_argv(INTERP, sizeof(INTERP) - 1, "/bin/sh", 7,
                                   argv, sizeof(argv), 3, &len, &n, NULL);
        TEST_ASSERT(b != NULL, "the rewrite builds");
        u32 nuls = 0;
        for (u32 i = 0; i < len; i++) if (b[i] == '\0') nuls++;
        TEST_EXPECT_EQ((u64)nuls, (u64)n, "exactly argc NULs (the frame contract)");
        TEST_EXPECT_EQ((u64)b[len - 1], 0ull, "the block ends in a NUL");
        TEST_EXPECT_EQ((u64)n, 7ull, "argc 3 -> 7");
        proc_call_free(current_thread()->proc, b, len);
    }

    // (3) argc == 0. Representable on both entries and unrepresentable through
    // a loader that must name a pathname, so the program is handed an empty
    // argv[0] and sees argc == 1 -- the DISTRO.md section 3.2 ledger row.
    {
        char *b = exec_interp_argv(INTERP, sizeof(INTERP) - 1, "/bin/true", 9,
                                   NULL, 0, 0, &len, &n, NULL);
        TEST_ASSERT(b != NULL, "the rewrite builds with no argv at all");
        static const char *want[] = { INTERP, "--argv0", "", "--", "/bin/true" };
        TEST_EXPECT_EQ(argv_blob_differs_at(b, len, want, 5), -1,
            "argc 0 yields an EMPTY argv0 slot, never a missing one");
        TEST_EXPECT_EQ((u64)n, 5ull, "argc 0 -> 5 slots (the app then sees 1)");
        proc_call_free(current_thread()->proc, b, len);
    }

    // (4) The bounds REFUSE rather than truncate. An argv block already at the
    // ABI ceiling cannot absorb four more slots, and the honest answer is a
    // failed exec -- a silently shortened vector would run the program with
    // arguments it never received.
    {
        char *big = kmalloc(EXEC_ARGV_DATA_MAX, 0);   // not a static: the image's L3 window
        TEST_ASSERT(big != NULL, "kmalloc the ceiling-sized argv block");
        for (u32 i = 0; i < EXEC_ARGV_DATA_MAX - 1; i++) big[i] = 'x';
        big[EXEC_ARGV_DATA_MAX - 1] = '\0';
        u64 rw = (u64)(uintptr_t)exec_interp_argv(
                           INTERP, sizeof(INTERP) - 1, "/bin/x", 6,
                           big, EXEC_ARGV_DATA_MAX, 1, &len, &n, NULL);
        kfree(big);
        TEST_EXPECT_EQ(rw, 0ull, "an argv block at the ceiling REFUSES the rewrite");
    }
    {
        // The COUNT ceiling, independently: one NUL per slot, argc at the max.
        static char many[EXEC_ARGV_MAX];
        for (u32 i = 0; i < sizeof(many); i++) many[i] = '\0';
        TEST_EXPECT_EQ((u64)(uintptr_t)exec_interp_argv(
                           INTERP, sizeof(INTERP) - 1, "/bin/x", 6,
                           many, sizeof(many), EXEC_ARGV_MAX, &len, &n, NULL), 0ull,
            "an argc at the ceiling REFUSES the rewrite");
    }

    // (5) A mis-packed input (argc > 0 but argv[0] unterminated within the
    // block) is refused here rather than carried into the frame builder, whose
    // answer to a bad count is an extinction.
    {
        static const char bad[] = { 'l', 's' };          // no NUL anywhere
        TEST_EXPECT_EQ((u64)(uintptr_t)exec_interp_argv(
                           INTERP, sizeof(INTERP) - 1, "/bin/ls", 7,
                           bad, sizeof(bad), 1, &len, &n, NULL), 0ull,
            "an unterminated argv[0] REFUSES the rewrite");
    }
    {
        // ...and the same for the TAIL. Both production entries validate this
        // before the rewrite runs, so this guards the EXPORTED surface rather
        // than a live path -- which is precisely the case that would rot.
        static const char bad[] = { 'l', 's', '\0', '-', 'l' };   // no final NUL
        TEST_EXPECT_EQ((u64)(uintptr_t)exec_interp_argv(
                           INTERP, sizeof(INTERP) - 1, "/bin/ls", 7,
                           bad, sizeof(bad), 2, &len, &n, NULL), 0ull,
            "an argv block not ending in a NUL REFUSES the rewrite");
    }

    // (6) SELF-AUDIT SA-1/SA-9. The rules that make the NUL-count identity hold
    // for ANY input rather than only for the two production callers. Each of
    // these desyncs argc from the block's NUL count, and the frame builder
    // answers a desync with an EXTINCTION -- so each must be refused here.
    {
        static const char argv[] = "ls\0-l";              // 2 NULs
        // argc that OVERSTATES the block.
        TEST_EXPECT_EQ((u64)(uintptr_t)exec_interp_argv(
                           INTERP, sizeof(INTERP) - 1, "/bin/ls", 7,
                           argv, sizeof(argv), 3, &len, &n, NULL), 0ull,
            "argc disagreeing with the block's NUL count REFUSES");
        // an embedded NUL in the PATH would split one slot into two.
        TEST_EXPECT_EQ((u64)(uintptr_t)exec_interp_argv(
                           INTERP, sizeof(INTERP) - 1, "/bin\0ls", 7,
                           argv, sizeof(argv), 2, &len, &n, NULL), 0ull,
            "an embedded NUL in the path REFUSES");
        // ...and in the interpreter.
        TEST_EXPECT_EQ((u64)(uintptr_t)exec_interp_argv(
                           "/lib\0ld", 7, "/bin/ls", 7,
                           argv, sizeof(argv), 2, &len, &n, NULL), 0ull,
            "an embedded NUL in the interpreter REFUSES");
        // A zero-length path would have the ldso open("").
        TEST_EXPECT_EQ((u64)(uintptr_t)exec_interp_argv(
                           INTERP, sizeof(INTERP) - 1, "", 0,
                           argv, sizeof(argv), 2, &len, &n, NULL), 0ull,
            "an empty program path REFUSES");
        TEST_EXPECT_EQ((u64)(uintptr_t)exec_interp_argv(
                           "", 0, "/bin/ls", 7,
                           argv, sizeof(argv), 2, &len, &n, NULL), 0ull,
            "an empty interpreter path REFUSES");
    }
}
