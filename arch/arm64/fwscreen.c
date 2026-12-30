// See fwscreen.h. What is asked and what an answer has to pass is lib/fwpicture.c, how the text is painted
// lib/logscreen.c, where the mailbox is fwscreen_tree.c.

#include "fwscreen.h"

#include "cache.h"
#include "exception.h"
#include "fwscreen_tree.h"
#include "halls.h"
#include "kaslr.h"
#include "mmio.h"
#include "mmu.h"
#include "timer.h"
#include "uart.h"

#include "../../mm/phys.h"

#include <thylacine/dtb.h>
#include <thylacine/extinction.h>
#include <thylacine/fault_test.h>
#include <thylacine/fwpicture.h>
#include <thylacine/logscreen.h>
#include <thylacine/mmio_handle.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/thread.h>

#define TURN_NS         (100ull * 1000000ull)
#define LEAVE_PAGES     256u            // of the kernel's range for registers, for all that is mapped later
#define CLOCK_LOOKS     (1u << 20)      // at a counter that has to move
static const char MAILBOX[] = "the firmware's mailbox";

// The questions, in a page of the image with nothing else in it. The image is held, so nobody is ever given this page: an
// answer that comes after all lies here.
static volatile u32 g_page[PAGE_SIZE / sizeof(u32)] __attribute__((aligned(PAGE_SIZE)));
static volatile u8 *g_mailbox;
static struct fwscreen_regs g_regs;
static u64 g_hz;

static enum screen_state { NO_SCREEN, SCREEN, MAILBOX_GONE } g_state;
static struct fwp_picture g_picture;
static struct logpicture g_to;
static const u32 *g_ring;

// Who has this paints the log, and has what is below. Nobody waits for it.
static bool g_painting;
static struct logscreen g_screen;
static u64 g_seen;
static bool g_open;                     // a place was not there yet

// timer_now_ns is 0 until timer_init, which comes later.
static u64 now(void) {
    const u64 c = timer_get_counter();
    return c / g_hz * 1000000000ull + c % g_hz * 1000000000ull / g_hz;
}

static bool clock_moves(void) {
    g_hz = timer_read_hz();
    if (g_hz == 0) return false;
    const u64 first = timer_get_counter();
    for (u32 i = 0; i < CLOCK_LOOKS; i++) if (timer_get_counter() != first) return true;
    return false;
}

static void pause(u64 ns) {
    const u64 from = now();
    while (now() - from < ns) __asm__ __volatile__("yield");
}

static u32 get(u32 at) { return io_read32(g_mailbox + at); }
static void set(u32 at, u32 value) { io_write32(g_mailbox + at, value); }

static void sweep(void) {
    dsb_sy();
    dc_civac_range(g_page, sizeof(g_page));
    dsb_sy();
}

static bool is_ram(u64 pa, u64 size)  { return ram_meets_ram(phys_map(), pa, size); }
static bool is_kept(u64 pa, u64 size) { return ram_meets_held(phys_map(), pa, size); }

static const char *find(struct fwp_mail *m) {
    const paddr_t page = kaslr_kernel_pa_start() + ((u64)(uintptr_t)g_page - kaslr_kernel_high_base());
    const char *const why = fwscreen_from_tree(phys_map(), 1ull << mmu_pa_bits(), page, &g_regs);
    if (why) return why;
    if (!clock_moves()) return "no clock that moves";
    g_mailbox = kobj_mmio_map_kernel(g_regs.mailbox, FWSCREEN_MAILBOX);
    if (!g_mailbox) return "the mailbox's registers cannot be used";
    *m = (struct fwp_mail){
        .get = get, .set = set, .handed_over = sweep, .taken_back = sweep, .now = now, .pause = pause, .is_ram = is_ram, .is_kept = is_kept,
        .page = g_page, .page_bus = g_regs.page_bus, .ram_bus = g_regs.ram_bus, .ram_pa = g_regs.ram_pa, .ram_size = g_regs.ram_size,
    };
#ifdef THYLACINE_FAULT_TEST_screen_of_qemu
    fault_test_screen_of_qemu(m);
#endif
    return 0;
}

static void say(const char *what, const char *why) {
    uart_puts("  screen: ");
    uart_puts(what);
    uart_puts(why);
    uart_puts("\n");
}

void fwscreen_init(void) {
    switch (dtb_bootargs_word("thylacine.log-screen=", "firmware")) {
    case DTB_WORD_IS: break;
    // Not the text that stands there.
    case DTB_WORD_OTHER: say("off: ", "thylacine.log-screen is there more than once, or is not firmware"); return;
    case DTB_WORD_NONE: return;
    }
    struct fwp_mail m;
    enum fwp_end end = FWP_NONE;
    const char *why = find(&m);
    if (!why) {
        // What waits from before is not the mailbox's.
        exception_bus_error_look("the memory and the console");
        end = fwp_ask(&m, &g_picture, &why);
        exception_bus_error_look(MAILBOX);
    }
    void *at = 0;
    if (end == FWP_PICTURE) {
        at = mmu_map_shown(g_picture.pa, (size_t)g_picture.pitch * FWP_HEIGHT, LEAVE_PAGES);
        if (!at) {
            why = "no room for it in the kernel's map";
            end = fwp_give_back(&m);
            exception_bus_error_look(MAILBOX);
        }
    }
    if (end != FWP_PICTURE) say("no picture: ", why);
    switch (end) {
    case FWP_PICTURE: break;
    case FWP_NONE: return;
    case FWP_LOST:
        g_state = MAILBOX_GONE;
        say("the firmware may still answer, so nobody asks it again: ", "this start has no card");
        return;
    case FWP_UNKNOWN: extinction("the monitor may be showing memory of ours: the firmware does not say what became of a picture");
    }
    uart_puts("  screen: what is printed is on the monitor too: a picture at ");
    uart_puthex64(g_picture.pa);
    uart_puts(", ");
    uart_putdec(g_picture.pitch);
    uart_puts(" bytes a line; the display is the kernel's until the reset\n");
    g_ring = uart_mirror();
    g_to = (struct logpicture){ .px = at, .pitch = g_picture.pitch };
    logscreen_begin(&g_screen, g_to);
    g_state = SCREEN;
    fwscreen_turn();
    exception_bus_error_look("the monitor's picture");
}

bool fwscreen_on(void) { return g_state == SCREEN; }

static void paint(u64 upto, bool hurry) {
    if (__atomic_exchange_n(&g_painting, true, __ATOMIC_ACQUIRE)) return;
    if (upto != g_seen || g_open) {
        g_seen = upto;
        g_open = logscreen_turn(&g_screen, g_ring, upto, now(), hurry);
        dsb_sy();
    }
    __atomic_store_n(&g_painting, false, __ATOMIC_RELEASE);
}

void fwscreen_turn(void) {
    if (fwscreen_on()) paint(uart_written(), false);
}

static int never(void *arg) { (void)arg; return 0; }

static void painter_main(void) {
    static struct Rendez tick = RENDEZ_INIT;
    for (;;) {
        fwscreen_turn();
        (void)tsleep(&tick, never, NULL, timer_now_ns() + TURN_NS);
    }
}

void fwscreen_start(void) {
    if (!fwscreen_on()) return;
    struct Thread *const painter = thread_create(kproc(), painter_main);
    if (!painter) extinction("fwscreen_start: thread alloc failed");
    ready(painter);
}

void fwscreen_last(u64 from) {
    if (extinction_mmu_off() || !fwscreen_on()) return;
    struct logspan registers;
    halls_registers(&registers.from, &registers.to);
    logscreen_last(g_to, g_ring, (struct logspan){ from, uart_written() }, registers);
    dsb_sy();
    // What was printed before them and behind the last turn. The painter may never come again: before it is a thread it is this
    // CPU, and a thread's alarm is the clock's of one CPU, which may be this one. So it waits for no byte either.
    paint(from, true);
}

bool fwscreen_held(u32 i, u64 *pa, u64 *size, const char **what) {
    if (i != 0 || g_state == NO_SCREEN) return false;
    const bool gone = g_state == MAILBOX_GONE;
    *pa = gone ? g_regs.mailbox : g_picture.pa;
    *size = gone ? FWSCREEN_MAILBOX : g_picture.size;
    *what = gone ? MAILBOX : "the monitor's picture";
    return true;
}

#if defined(KERNEL_TESTS) || defined(THYLACINE_FAULT_TEST_screen_gone)
void fwscreen_show_for_test(u32 *px, u32 pitch) {
    static enum screen_state before;                    // never SCREEN
    if (!px) {
        g_state = before;
        return;
    }
    before = g_state;
    if (!clock_moves()) return;
    g_picture = (struct fwp_picture){ .pa = kva_to_pa(px), .pitch = pitch, .size = pitch * FWP_HEIGHT };
    g_ring = uart_mirror();
    g_to = (struct logpicture){ .px = px, .pitch = pitch };
    logscreen_begin(&g_screen, g_to);
    g_seen = 0;
    g_open = false;
    g_state = SCREEN;
}

void fwscreen_lose_for_test(void) {
    // None of its lines may come to lie in the range of the registers.
    g_to.px = (volatile u32 *)(uintptr_t)(VMALLOC_BASE - (64ull << 20));
}
#endif
