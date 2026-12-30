// arch/arm64/fwscreen.c with all that it asks made up here, for tools/test-fwscreen.py: what it does in which order, for each
// end that the questions can have. What it does is written down as a text, and compared with one.
//
// The page of the questions is there twice, as the CPU sees it through its cache and as it is in memory, which is all that a
// firmware sees: QEMU has no such difference. A line that the CPU has written goes over what is in memory when it is cleaned,
// and one that it has not written is read from there again only when it was given up. Neither has happened before the barrier.
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <thylacine/dtb.h>
#include <thylacine/extinction.h>
#include <thylacine/fwpicture.h>
#include <thylacine/logscreen.h>
#include <thylacine/mmio_handle.h>

#include "exception.h"
#include "fwscreen.h"
#include "fwscreen_tree.h"
#include "halls.h"
#include "kaslr.h"
#include "mmu.h"
#include "uart.h"

#define MAILBOX     0xfe00b880u
#define PICTURE     0x3c100000u
#define PAGE_BUS    0xc0412000u
#define PAGE        4096u
#define LINE        64u

// ---- what is seen

static char g_seen[8192];
static u32 g_nseen;
#define SEEN(...) (g_nseen += (u32)snprintf(g_seen + g_nseen, sizeof(g_seen) - g_nseen, __VA_ARGS__), g_nseen = g_nseen < sizeof(g_seen) ? g_nseen : sizeof(g_seen) - 1u)
static jmp_buf g_end;

// ---- the case

static struct {
    enum dtb_word word;
    const char *tree;               // why it says no
    bool no_registers, no_room, no_thread, mmu_off, clock_stands, no_rate;
    enum fwp_end end, back;
    u64 written;
    bool hole;                      // the log has a place that is not there yet
} g;

// ---- the page, twice

static u8 g_memory[PAGE], g_clean[PAGE];
static volatile u8 *g_page;
static bool g_way[PAGE / LINE];
static u32 g_lines;                 // on their way

void dc_civac_range(const volatile void *address, unsigned long bytes) {
    SEEN("sweep\n");
    if (!g_page) g_page = (volatile u8 *)(uintptr_t)address;
    if (address != g_page || bytes != PAGE) SEEN("sweeps %lu bytes at %ld\n", bytes, (long)((const volatile u8 *)address - g_page));
    for (u32 i = 0; i < PAGE / LINE; i++) g_way[i] = true;
    g_lines = PAGE / LINE;
}

void dsb_sy(void) {
    SEEN("barrier\n");
    for (u32 i = 0; g_lines && i < PAGE; i += LINE) {
        if (!g_way[i / LINE]) continue;
        u8 line[LINE];
        for (u32 k = 0; k < LINE; k++) line[k] = g_page[i + k];
        if (memcmp(line, g_clean + i, LINE)) memcpy(g_memory + i, line, LINE);
        for (u32 k = 0; k < LINE; k++) g_page[i + k] = g_clean[i + k] = g_memory[i + k];
        g_way[i / LINE] = false;
    }
    g_lines = 0;
}

// ---- the clock: 16 ns more at each look

static u64 g_count = 77;
static u32 g_looks;
u64 timer_get_counter(void) {
    if (++g_looks > 3000000u) { SEEN("looks at the clock for ever\n"); longjmp(g_end, 3); }
    return g.clock_stands ? g_count : g_count++;
}
u64 timer_read_hz(void) { return g.no_rate ? 0 : 62500000u; }

// ---- the questions: of what fwp_ask does, what goes through the hands of the one that asks

static u8 g_registers[64];
u32 io_read32(const volatile void *address) { return 0x1000u + (u32)((const volatile u8 *)address - g_registers); }
void io_write32(volatile void *address, u32 value) { SEEN("register %x = %x\n", (u32)((volatile u8 *)address - g_registers), value); }

static u32 in_memory(u32 at) { u32 v; memcpy(&v, g_memory + 4u * at, 4); return v; }

static void one_question(const struct fwp_mail *m, u32 n) {
    for (u32 i = 0; i < FWP_WORDS; i++) m->page[i] = n * 1000u + i;
    m->handed_over();
    bool there = true;
    for (u32 i = 0; i < FWP_WORDS; i++) there = there && in_memory(i) == n * 1000u + i;
    if (!there) SEEN("the firmware does not see the question\n");
    for (u32 i = 0; i < FWP_WORDS; i++) { const u32 v = n * 7000u + i; memcpy(g_memory + 4u * i, &v, 4); }
    m->taken_back();
    for (u32 i = 0; i < FWP_WORDS; i++) there = there && m->page[i] == n * 7000u + i;
    if (!there) SEEN("the answer is not seen\n");
}

enum fwp_end fwp_ask(const struct fwp_mail *m, struct fwp_picture *out, const char **why) {
    SEEN("asks by page %x, window %x>%llx+%llx\n", m->page_bus, m->ram_bus, (unsigned long long)m->ram_pa, (unsigned long long)m->ram_size);
    if (m->get(0x18) != 0x1018u) SEEN("another register is read\n");
    m->set(0x20, 5);
    if (((uintptr_t)m->page & (PAGE - 1u)) != 0) SEEN("the page is not one\n");
    const u64 from = m->now(), counted = g_count;
    m->pause(1000000);
    const u64 took = m->now() - from, real = 16u * (g_count - counted);
    if (took < 1000000u || took > 1000100u || took != real) SEEN("a millisecond takes %llu ns, and is %llu\n", (unsigned long long)real, (unsigned long long)took);
    if (!m->is_ram(1, 2) || !m->is_kept(3, 4)) SEEN("the map is not asked\n");
    one_question(m, 1);
    one_question(m, 2);
    if (g.end == FWP_PICTURE) *out = (struct fwp_picture){ .pa = PICTURE, .pitch = 2560, .size = 0x1c2000 };
    else *why = "a reason";
    return g.end;
}

enum fwp_end fwp_give_back(const struct fwp_mail *m) {
    SEEN("gives it back\n");
    one_question(m, 3);
    return g.back;
}

// ---- the kernel around it

static struct ram_map g_map;
const struct ram_map *phys_map(void) { return &g_map; }
bool ram_meets_ram(const struct ram_map *m, u64 pa, u64 size) { return m == &g_map && pa == 1 && size == 2; }
bool ram_meets_held(const struct ram_map *m, u64 pa, u64 size) { return m == &g_map && pa == 3 && size == 4; }
u32 mmu_pa_bits(void) { return 36; }
u64 kaslr_kernel_pa_start(void) { return 0x80000; }
u64 kaslr_kernel_high_base(void) { return 0; }

const char *fwscreen_from_tree(const struct ram_map *m, paddr_t reach, paddr_t page, struct fwscreen_regs *r) {
    if (m != &g_map || reach != 1ull << 36 || (g_page && page != 0x80000u + (uintptr_t)g_page)) SEEN("the tree is asked for another page\n");
    if (g.tree) return g.tree;
    *r = (struct fwscreen_regs){ .mailbox = MAILBOX, .page_bus = PAGE_BUS, .ram_bus = 0xc0000000u, .ram_pa = 0x1000, .ram_size = 0x40000000 };
    return 0;
}

enum dtb_word dtb_bootargs_word(const char *name, const char *value) {
    if (strcmp(name, "thylacine.log-screen=") || strcmp(value, "firmware")) SEEN("another word is looked for\n");
    return g.word;
}

volatile void *kobj_mmio_map_kernel(u64 pa, u64 size) {
    SEEN("maps %llx+%llx\n", (unsigned long long)pa, (unsigned long long)size);
    return g.no_registers ? NULL : g_registers;
}

static u32 g_px[16];
void *mmu_map_shown(paddr_t pa, size_t size, u32 leave) {
    SEEN("shows %llx+%zx, leaves %u\n", (unsigned long long)pa, size, leave);
    return g.no_room ? NULL : g_px;
}

void exception_bus_error_look(const char *step) { SEEN("bus? %s\n", step); }
int extinction_mmu_off(void) { return g.mmu_off; }
void extinction(const char *msg) { SEEN("EXTINCTION %s\n", msg); longjmp(g_end, 1); }

void uart_puts(const char *s) { SEEN("%s", s); }
void uart_puthex64(u64 v) { SEEN("0x%llx", (unsigned long long)v); }
void uart_putdec(u64 v) { SEEN("%llu", (unsigned long long)v); }
uint64_t uart_written(void) { return g.written; }
static const u32 g_ring[1];
const u32 *uart_mirror(void) { return g_ring; }
void halls_registers(u64 *from, u64 *to) { *from = 70; *to = 80; }

static struct logscreen *g_log;
void logscreen_begin(struct logscreen *s, struct logpicture to) {
    SEEN("begins, %s, %u bytes a line%s\n", to.px == g_px ? "there" : "elsewhere", to.pitch, fwscreen_on() ? ", and is on already" : "");
    g_log = s;
}
static void (*g_meanwhile)(void);       // somebody else, in the middle of a turn
bool logscreen_turn(struct logscreen *s, const u32 ring[LOGRING_PLACES], u64 written, u64 now_ns, bool hurry) {
    static u64 last;
    SEEN("turn to %llu%s%s%s\n", (unsigned long long)written, hurry ? " in a hurry" : "", s == g_log && ring == g_ring ? "" : " of another log", now_ns >= last ? "" : " back in time");
    last = now_ns;
    void (*const other)(void) = g_meanwhile;
    g_meanwhile = NULL;
    if (other) other();
    return g.hole && !hurry;
}
void logscreen_last(struct logpicture to, const u32 ring[LOGRING_PLACES], struct logspan words, struct logspan without) {
    SEEN("last words %llu to %llu without %llu to %llu%s\n", (unsigned long long)words.from, (unsigned long long)words.to,
         (unsigned long long)without.from, (unsigned long long)without.to, to.px == g_px && ring == g_ring ? "" : " elsewhere");
}

// The painter's thread runs its loop three times.
static void (*g_entry)(void);
static u32 g_naps;
u64 timer_now_ns(void) { return 1000; }
int tsleep(struct Rendez *r, int (*cond)(void *), void *arg, u64 deadline) {
    (void)r;
    SEEN("sleeps to %llu%s\n", (unsigned long long)deadline, cond(arg) ? ", or not at all" : "");
    g.written += 5;
    if (++g_naps == 3) longjmp(g_end, 2);
    return 0;
}
struct Proc *kproc(void) { return (struct Proc *)g_px; }
struct Thread *thread_create(struct Proc *p, void (*entry)(void)) {
    SEEN("a thread%s\n", p == (struct Proc *)g_px ? "" : " of another");
    g_entry = entry;
    return g.no_thread ? NULL : (struct Thread *)g_px;
}
void ready(struct Thread *t) { SEEN("ready%s\n", t == (struct Thread *)g_px ? "" : " another"); }

// ---- the cases: one, and the program ends, for the file keeps what it was told

static void held(void) {
    u64 pa = 0, size = 0; const char *what = "";
    for (u32 i = 0; i < 3 && fwscreen_held(i, &pa, &size, &what); i++) SEEN("held: %s %llx+%llx\n", what, (unsigned long long)pa, (unsigned long long)size);
    SEEN("%s\n", fwscreen_on() ? "on" : "off");
}

#define SWEPT   "barrier\nsweep\nbarrier\n"
#define ONE     SWEPT SWEPT                             // for the firmware, and from it
#define MAIL    "bus? the firmware's mailbox\n"
#define WHOLE   "maps fe00b880+40\nbus? the memory and the console\nasks by page c0412000, window c0000000>1000+40000000\nregister 20 = 5\n" ONE ONE MAIL
#define BACK    "gives it back\n" ONE MAIL
#define TURN(n) "turn to " #n "\nbarrier\n"
#define SHOWS   "shows 3c100000+1c2000, leaves 256\n"
#define THERE   "  screen: what is printed is on the monitor too: a picture at 0x3c100000, 2560 bytes a line; the display is the kernel's until the reset\n" \
                "begins, there, 2560 bytes a line\n" TURN(100) "bus? the monitor's picture\n"
#define HELD    "held: the monitor's picture 3c100000+1c2000\non\n"

static void a_dying_cpu(void) { fwscreen_last(60); }
static void another_turn(void) { fwscreen_turn(); }

static const struct a_case { const char *name, *seen; } cases[] = {
    { "nobody asks", "off\n" },
    { "another word", "  screen: off: thylacine.log-screen is there more than once, or is not firmware\noff\n" },
    { "the tree says no", "  screen: no picture: no such board\noff\n" },
    { "no registers", "maps fe00b880+40\n  screen: no picture: the mailbox's registers cannot be used\noff\n" },
    { "a clock that stands", "  screen: no picture: no clock that moves\noff\n" },
    { "a clock without a rate", "  screen: no picture: no clock that moves\noff\n" },
    { "none", WHOLE "  screen: no picture: a reason\noff\n" },
    { "lost", WHOLE "  screen: no picture: a reason\n  screen: the firmware may still answer, so nobody asks it again: this start has no card\n"
              "held: the firmware's mailbox fe00b880+40\noff\n" },
    { "unknown", WHOLE "  screen: no picture: a reason\nEXTINCTION the monitor may be showing memory of ours: the firmware does not say what became of a picture\noff\n" },
    { "a picture", WHOLE SHOWS THERE HELD },
    { "no room", WHOLE SHOWS BACK "  screen: no picture: no room for it in the kernel's map\noff\n" },
    { "no room, and not surely given back", WHOLE SHOWS BACK "  screen: no picture: no room for it in the kernel's map\n"
              "EXTINCTION the monitor may be showing memory of ours: the firmware does not say what became of a picture\noff\n" },
    // A turn with nothing new is none, but where a place was not there yet.
    { "turns", WHOLE SHOWS THERE "nothing new\n" TURN(120) "nothing new\n" TURN(130) "a hole\n" TURN(130) "it came\nand now\n" HELD },
    { "last words", WHOLE SHOWS THERE "last words 60 to 100 without 70 to 80\nbarrier\nturn to 60 in a hurry\nbarrier\n" TURN(100) HELD },
    { "last words with a hole", WHOLE SHOWS THERE "last words 100 to 100 without 70 to 80\nbarrier\nturn to 100 in a hurry\nbarrier\nand now\n" HELD },
    { "last words in the middle of a turn", WHOLE SHOWS THERE "turn to 110\nlast words 60 to 110 without 70 to 80\nbarrier\nbarrier\nand now\n" TURN(111) HELD },
    { "a turn in the middle of another", WHOLE SHOWS THERE TURN(110) "and now\n" TURN(111) HELD },
    { "last words without a map", WHOLE SHOWS THERE HELD },
    { "last words without a picture", WHOLE "  screen: no picture: a reason\n  screen: the firmware may still answer, so nobody asks it again: this start has no card\n"
              "held: the firmware's mailbox fe00b880+40\noff\n" },
    { "the thread", WHOLE SHOWS THERE "a thread\nready\nsleeps to 100001000\n" TURN(105) "sleeps to 100001000\n" TURN(110) "sleeps to 100001000\n" HELD },
    { "a thread for nobody", "off\n" },
    { "no thread", WHOLE SHOWS THERE "a thread\nEXTINCTION fwscreen_start: thread alloc failed\n" HELD },
};
#define CASES (sizeof(cases) / sizeof(cases[0]))

static void behind(const char *name) {
    if (!strcmp(name, "turns")) {
        fwscreen_turn(); SEEN("nothing new\n");
        g.written = 120; fwscreen_turn(); fwscreen_turn(); SEEN("nothing new\n");
        g.written = 130; g.hole = true; fwscreen_turn(); SEEN("a hole\n");
        g.hole = false; fwscreen_turn(); SEEN("it came\n");
        fwscreen_turn(); SEEN("and now\n");
    }
    if (!strcmp(name, "last words")) { fwscreen_last(60); fwscreen_turn(); }
    if (!strcmp(name, "last words with a hole")) { fwscreen_last(100); g.hole = false; fwscreen_turn(); SEEN("and now\n"); }
    if (!strcmp(name, "last words in the middle of a turn")) { g.written = 110; g_meanwhile = a_dying_cpu; fwscreen_turn(); SEEN("and now\n"); g.written = 111; fwscreen_turn(); }
    if (!strcmp(name, "a turn in the middle of another")) { g.written = 110; g_meanwhile = another_turn; fwscreen_turn(); SEEN("and now\n"); g.written = 111; fwscreen_turn(); }
    if (!strcmp(name, "last words without a map")) { g.mmu_off = true; fwscreen_last(60); }
    if (!strcmp(name, "last words without a picture")) { fwscreen_last(60); fwscreen_turn(); }
    if (!strcmp(name, "the thread")) { fwscreen_start(); g_entry(); }
    if (!strcmp(name, "a thread for nobody") || !strcmp(name, "no thread")) fwscreen_start();
}

int main(int argc, char **argv) {
    if (argc == 1) { printf("%zu\n", CASES); return 0; }
    const u32 n = (u32)strtoul(argv[1], NULL, 10);
    const struct a_case *const c = &cases[n];
    const char *const name = c->name;
#define IS(x) (!strcmp(name, x))
    g.word = IS("nobody asks") || IS("a thread for nobody") ? DTB_WORD_NONE : IS("another word") ? DTB_WORD_OTHER : DTB_WORD_IS;
    g.tree = IS("the tree says no") ? "no such board" : NULL;
    g.no_registers = IS("no registers");
    g.clock_stands = IS("a clock that stands");
    g.no_rate = IS("a clock without a rate");
    g.no_room = !strncmp(name, "no room", 7);
    g.back = IS("no room") ? FWP_NONE : FWP_UNKNOWN;
    g.no_thread = IS("no thread");
    g.hole = IS("last words with a hole");
    g.end = IS("none") ? FWP_NONE : IS("lost") || IS("last words without a picture") ? FWP_LOST : IS("unknown") ? FWP_UNKNOWN : FWP_PICTURE;
    g.written = 100;
    if (!setjmp(g_end)) {
        fwscreen_init();
        behind(name);
    }
    held();
    if (!strcmp(g_seen, c->seen)) { printf("ok   %s\n", name); return 0; }
    u32 at = 0;
    while (g_seen[at] && g_seen[at] == c->seen[at]) at++;
    while (at && g_seen[at - 1u] != '\n') at--;
    printf("FAIL %s: \"%.*s\", not \"%.*s\"\n", name, (int)strcspn(g_seen + at, "\n"), g_seen + at, (int)strcspn(c->seen + at, "\n"), c->seen + at);
    return 1;
}
