// What the kernel prints, on a picture (arch/arm64/fwscreen.h). In the first two the picture is memory of ours, for hardly
// a machine that the suite runs on has a firmware that gives one. The third is for those that do.
//
//   fwscreen.map_for_a_picture
//     Memory for a picture is mapped past the caches, writable and never executable; what is asked for wrongly, or leaves
//     too little of the range, is refused and takes nothing.
//
//   fwscreen.what_is_printed
//     Printed text comes on the picture by a turn, below the label. The last words come in the lines at the bottom, which
//     no turn touches, with the same letters, and leave the log as it was. What was printed before them and behind the last
//     turn comes into the log with them.
//
//   fwscreen.nobody_has_the_display
//     While there is a picture, its memory and every register of the display are the kernel's; behind a question that was
//     lost, the mailbox is.

#include "test.h"

#include "../../arch/arm64/fwscreen.h"
#include "../../arch/arm64/fwscreen_tree.h"
#include "../../arch/arm64/kaslr.h"
#include "../../arch/arm64/mmu.h"
#include "../../arch/arm64/uart.h"
#include "../../mm/phys.h"

#include <thylacine/dtb.h>
#include <thylacine/fwpicture.h>
#include <thylacine/logscreen.h>
#include <thylacine/mmio_handle.h>
#include <thylacine/page.h>
#include <thylacine/types.h>

#define PAR_PA      0x0000fffffffff000ull
#define PAR_ATTR_NC (0x44ull << 56)

// Mapped once more by this test, and that mapping is never given back.
static u8 g_shown[PAGE_SIZE] __attribute__((aligned(PAGE_SIZE)));

void test_fwscreen_map_for_a_picture(void) {
    const paddr_t pa = kaslr_kernel_pa_start() + ((u64)(uintptr_t)g_shown - kaslr_kernel_high_base());
    u8 *const one = mmu_map_shown(pa, 1, 0);
    TEST_ASSERT(one != NULL, "a page of memory was refused");
    const u64 par = mmu_translate_for_test(one, true);
    TEST_ASSERT((par & 1u) == 0 && (par & PAR_PA) == pa, "it cannot be written there, or it is another page");
    TEST_ASSERT((par >> 56) == (PAR_ATTR_NC >> 56), "it is written through the caches, or is a device's");

    TEST_ASSERT(!mmu_map_shown(pa + 4u, PAGE_SIZE, 0) && !mmu_map_shown(pa, 0, 0), "half a page, or none, was mapped");
    TEST_ASSERT(!mmu_map_shown(pa, (4u << 20) + 1u, 0) && !mmu_map_shown(pa, 1ull << 44, 0), "more was mapped than the range has");
    TEST_ASSERT(!mmu_map_shown(1ull << mmu_pa_bits(), PAGE_SIZE, 0) && !mmu_map_shown(~0ull - PAGE_SIZE + 1u, 2u * PAGE_SIZE, 0), "what no address reaches was mapped");
    TEST_ASSERT(!mmu_map_shown(pa, PAGE_SIZE, 1024), "it was mapped, and less is left than was asked for");
    TEST_ASSERT(mmu_map_shown(pa, PAGE_SIZE, 0) == one + PAGE_SIZE, "a refusal took a place");
}

#define PITCH   (FWP_WIDTH * 2u)
#define ORDER   9u                      // 2 MiB
#define LINES   (FWP_HEIGHT / LOGSCREEN_CELL_H)
_Static_assert((u64)PITCH * FWP_HEIGHT <= PAGE_SIZE << ORDER, "the picture has room");

// Two pictures' points of one line of text, as ink on that line's own ground: the ground is what a blank has, at the last column.
static bool inked(const u32 *px, u32 line, u32 y, u32 x) {
    const u32 *const row = px + (line * LOGSCREEN_CELL_H + y) * (PITCH / 4u);
    return row[x] != row[PITCH / 4u - 1u];
}

static u32 ink_of(const u32 *px, u32 line) {
    u32 n = 0;
    for (u32 y = 0; y < LOGSCREEN_CELL_H; y++) for (u32 x = 0; x < PITCH / 4u; x++) n += inked(px, line, y, x);
    return n;
}

static bool alike(const u32 *px, u32 a, u32 b) {
    for (u32 y = 0; y < LOGSCREEN_CELL_H; y++) for (u32 x = 0; x < PITCH / 4u; x++) if (inked(px, a, y, x) != inked(px, b, y, x)) return false;
    return true;
}

// How many lines of the log are the first of the last words.
static u32 in_the_log(const u32 *px) {
    u32 n = 0;
    for (u32 line = 1; line <= LOGSCREEN_LOG; line++) n += alike(px, line, 1u + LOGSCREEN_LOG);
    return n;
}

static u64 sum(const u32 *px, u32 line, u32 n) {
    u64 h = 14695981039346656037ull;
    for (u32 i = line * LOGSCREEN_CELL_H * (PITCH / 4u); i < (line + n) * LOGSCREEN_CELL_H * (PITCH / 4u); i++) h = (h ^ px[i]) * 1099511628211ull;
    return h;
}

void test_fwscreen_what_is_printed(void) {
    if (!test_requires(!fwscreen_on(), "a machine whose monitor the kernel does not use", 0, false, "none")) return;
    u64 pa, size, was_pa = 0, was_size = 0;
    const char *what;
    // The mailbox, where a question was lost. It has to be held still behind this.
    const bool was = fwscreen_held(0, &was_pa, &was_size, &what);
    struct page *const block = alloc_pages(ORDER, KP_ZERO);
    TEST_ASSERT(block != NULL, "2 MiB for the picture");
    u32 *const px = pa_to_kva(page_to_pa(block));
    fwscreen_show_for_test(px, PITCH);
    const bool held = fwscreen_held(0, &pa, &size, &what) && pa == page_to_pa(block) && size >= (u64)PITCH * FWP_HEIGHT && !fwscreen_held(1, &pa, &size, &what);
    const u32 label = ink_of(px, 0), blank = ink_of(px, LINES - 1u);

    uart_puts("\n");              // behind the name of the test
    const u64 from = uart_written();
    uart_puts("  fwscreen: words that a picture has to show\n");
    fwscreen_turn();
    const u64 log = sum(px, 0, 1u + LOGSCREEN_LOG), strip = sum(px, 1u + LOGSCREEN_LOG, LOGSCREEN_LAST);
    const u32 dark = px[(1u + LOGSCREEN_LOG) * LOGSCREEN_CELL_H * (PITCH / 4u)];
    fwscreen_last(from);
    const u32 red = px[(1u + LOGSCREEN_LOG) * LOGSCREEN_CELL_H * (PITCH / 4u)];
    const bool kept = sum(px, 0, 1u + LOGSCREEN_LOG) == log;
    const u32 words = ink_of(px, 1u + LOGSCREEN_LOG);
    const bool there = in_the_log(px) == 1u;
    fwscreen_last(uart_written());
    const u32 none = ink_of(px, 1u + LOGSCREEN_LOG);
    static const char late[] = "  fwscreen: what nobody has painted yet\n";
    uart_puts(late);
    const u64 again = uart_written();
    uart_puts(late);
    fwscreen_last(again);
    const u32 once = in_the_log(px);
    fwscreen_turn();
    const u32 twice = in_the_log(px);
    const u64 all = sum(px, 0, LINES);
    fwscreen_show_for_test(NULL, 0);
    const bool still = fwscreen_held(0, &pa, &size, &what) == was && (!was || (pa == was_pa && size == was_size));
    uart_puts(late);
    fwscreen_turn();
    fwscreen_last(from);
    const bool off = !fwscreen_on() && sum(px, 0, LINES) == all;
    free_pages(block, ORDER);

    TEST_ASSERT(held, "a driver could be given the picture");
    TEST_ASSERT(label != 0 && blank == 0, "premise: a label and nothing else");
    TEST_ASSERT(dark == 0 && strip != 0, "a turn painted where the last words come");
    TEST_ASSERT(words != 0 && red != 0, "the last words are not there");
    TEST_ASSERT(there, "the log does not have the line that the last words have");
    TEST_ASSERT(kept, "the last words changed the log");
    TEST_ASSERT(none == 0, "last words that nobody said");
    TEST_ASSERT(once == 1u, "what was printed before the last words is not in the log, or they are too");
    TEST_ASSERT(twice == 2u, "a turn does not go on behind the last words");
    TEST_ASSERT(off, "it paints without a picture");
    TEST_ASSERT(still, "what was held before is not, or the picture is still");
}

static bool taken(u64 pa, u64 size) { return size != 0 && kobj_mmio_pa_claimed(pa, 1) && kobj_mmio_pa_claimed(pa + size - 1u, 1); }

void test_fwscreen_nobody_has_the_display(void) {
    u64 pa, size;
    const char *what;
    // A card may ask and get none: that is no fault, but then it is not the launcher's word that is missing.
    const bool asked = dtb_bootargs_word("thylacine.log-screen=", "firmware") == DTB_WORD_IS;
    if (!test_requires(fwscreen_held(0, &pa, &size, &what), asked ? "a firmware that gives a picture" : "thylacine.log-screen", 0, false, "nothing is held")) return;
    for (u32 i = 0; fwscreen_held(i, &pa, &size, &what); i++) TEST_ASSERT(taken(pa, size), "a program could have the picture, or the mailbox");
    if (!fwscreen_on()) return;
    u32 tried = 0;
    for (u32 i = 0; fwscreen_display(i); i++)
        for (u32 node = DTB_NODE_NONE; dtb_next_compat(fwscreen_display(i), &node); )
            for (int at = 0; at < dtb_node_regs(node); at++) {
                TEST_ASSERT(dtb_node_reg(node, (u32)at, &pa, &size) == DTB_REG_OK && taken(pa, size), "a program could have a register of the display");
                tried++;
            }
    TEST_ASSERT(tried != 0, "premise: a display that is in the tree");
}
