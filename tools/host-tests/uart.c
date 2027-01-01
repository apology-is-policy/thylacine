// arch/arm64/uart.c against two UARTs that are made up here, for tools/test-uart.py.
//
// They are what the manuals and the drivers of others say of them: 16 places each way and
// interrupts that are latched for the PL011, 8 places and levels for the AUX UART. The PL011's
// receive interrupt comes as the FIFO reaches its level, QEMU's one byte, and not while it is
// over it. Each access
// takes 100 ns of the clock, a character 87 us. The registers answer at their own address
// until the MMU is on, and then where they were mapped. Each case is a process of its own,
// for the driver keeps what it was told.
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <thylacine/cons.h>
#include <thylacine/extinction.h>

#include "mmu.h"
#include "uart.h"

#define ACCESS_NS 100u
#define CHARACTER_NS 86806u
#define MS 1000000ull
#define POWER_AT 0xfe215004u
#define MAPPED_AT 0x700000010000ull
#define PAGE 4096u
#define BREAK 0x400u
#define TOKEN 7

// The PL011's bits.
#define FR_BUSY (1u << 3)
#define FR_RXFE (1u << 4)
#define FR_TXFF (1u << 5)
#define FR_TXFE (1u << 7)
#define RIS_RX (1u << 4)
#define RIS_TX (1u << 5)
#define RIS_RT (1u << 6)

static struct {
    enum uart_kind kind;
    // What the case makes of it.
    bool off, held, clock_stands, endless, dead, silenced;
    u32 answer;                     // of all registers, once it is dead
    u64 character;
    const char *late;               // comes in right behind the look that finds nothing
    u32 thieves;                    // looks behind which others take each place, unless a lock is held
    bool beside;                    // another CPU prints, and is there before us each time
    bool peer_has_it;               // the sender's lock, for good
    unsigned cpu;                   // on which this runs
    const char *breaks_in;          // an interrupt prints this while there is no room,
    int breaks_at;                  // behind so many looks that found none, or as the counter is read (-1)
    u64 counter_takes;              // the next reading of the counter, before it has its value
    // The device: CR or CNTL, IMSC or IER, LCR, the PL011's latches, IBRD or BAUD, FBRD.
    u32 control, mask, line, raw, divisor, parts;
    u8 tx[16], shifter;
    u32 ntx;
    bool shifting;
    u64 out_at;
    u32 rx[16], nrx;
    // The machine around it.
    bool mmu_on;
    u64 now, map_pa, map_size;
    const void *locks[4];
    u32 nlocks, tries;
    const char *ring;               // the console's, on its way out
    // The record as it is in memory, and what is on its way there.
    u8 memory[sizeof(struct uart_kept)], way[sizeof(struct uart_kept)];
    bool leaves[sizeof(struct uart_kept) / 64 + 1];
    u32 cleaned;
    // What was seen.
    char wire[UART_KEPT + 1024];
    u32 nwire, accesses, writes, drains;
    u32 got[256], ngot;
    const char *wrong;
} d;

static void wrong(const char *what) { if (!d.wrong) d.wrong = what; }
static bool aux(void) { return d.kind == UART_AUX; }
static u32 places(void) { return aux() ? 8 : 16; }
static u64 registers(void) { return aux() ? 0xfe215040u : 0xfe201000u; }

static void run(void) {
    const u32 needed = aux() ? 1u << 1 : 1u << 8 | 1u;
    const bool on = (d.control & needed) == needed;
    for (;;) {
        if (d.shifting) {
            if (d.now < d.out_at) return;
            if (d.nwire < sizeof(d.wire)) d.wire[d.nwire++] = (char)d.shifter;
            d.shifting = false;
        } else {
            d.out_at = d.now;
        }
        if (!d.ntx || !on || d.held) return;
        d.shifter = d.tx[0];
        memmove(d.tx, d.tx + 1, --d.ntx);
        if (d.ntx == places() / 2) d.raw |= RIS_TX;
        d.shifting = true;
        d.out_at += d.character;
    }
}

static void pass(u64 ns) { d.now += ns; run(); }

static void hold(bool held) { d.held = held; run(); }

static void comes(u32 what) {
    if (d.nrx == places()) return;
    d.rx[d.nrx++] = what;
    if (d.nrx == 1) d.raw |= RIS_RX;
}

static void come(const char *text) { while (*text) comes((u8)*text++); }

static void nothing_waits(void) {
    const char *late = d.late;
    d.late = NULL;
    if (late) come(late);
}

static u32 receive(void) {
    if (!d.nrx) { wrong("it reads where nothing waits"); return 0; }
    const u32 what = d.rx[0];
    memmove(d.rx, d.rx + 1, --d.nrx * sizeof(u32));
    if (d.endless) comes('e');
    return what;
}

static void send(u32 value) {
    if (value > 0xff) wrong("it sends more than a byte");
    if (d.ntx == places()) { wrong("it sends into a full FIFO"); return; }
    d.tx[d.ntx++] = (u8)value;
    run();
}

static void somebody_takes_the_places(void) {
    if (!d.thieves || d.nlocks || d.ntx == places()) return;
    d.thieves--;
    while (d.ntx < places()) { d.tx[d.ntx++] = 't'; run(); }
}

// Whether its interrupt line is up.
static bool calls(void) {
    if (!aux()) return (d.raw & d.mask) != 0;
    return (d.mask & 12) == 12 && (((d.mask & 1) && d.nrx) || ((d.mask & 2) && d.ntx < places()));
}

// Which register: the offset, or POWER.
#define POWER 0x1000u
static void break_in(int here) {
    const char *text = d.breaks_in;
    if (!text || d.nlocks || d.ntx < places() || (d.breaks_at < 0) != (here < 0)) return;
    if (d.breaks_at > 0) { d.breaks_at--; return; }
    d.breaks_in = NULL;
    uart_puts(text);
}

static u32 which(const volatile void *address) {
    u64 at = (u64)(uintptr_t)address;
    pass(ACCESS_NS);
    if (d.beside && !d.nlocks) {
        d.beside = false;
        while (d.ntx < places()) if (!uart_tx_try_putc('o')) break;
        d.beside = true;
    }
    break_in(0);
    d.accesses++;
    if (d.mmu_on) {
        if (at < MAPPED_AT || at - MAPPED_AT + 4 > d.map_size) { wrong("it is not mapped there"); return 0xffff; }
        at = d.map_pa + (at - MAPPED_AT);
    }
    if (at == POWER_AT && aux()) return POWER;
    if (d.off) wrong("a register was touched while it is off");
    if (at < registers() || at - registers() >= PAGE) { wrong("that is not its address"); return 0xffff; }
    return (u32)(at - registers());
}

u32 io_read32(const volatile void *address) {
    const u32 at = which(address);
    if (d.dead) return d.answer;
    if (at == POWER) return d.off ? 6 : 7;
    if (aux()) switch (at) {
    case 0x00:
        if (d.line & 0x80) { wrong("the speed is read for a character"); return 0; }
        return receive();
    case 0x04: return d.line & 0x80 ? 0 : d.mask;
    case 0x0c: return d.line;
    case 0x14: {
        const u32 state = (d.nrx ? 1u : 0) | (d.ntx < places() ? 1u << 5 : 0) | (!d.ntx && !d.shifting ? 1u << 6 : 0);
        if (!d.nrx) nothing_waits();
        somebody_takes_the_places();
        return state;
    }
    case 0x20: return d.control;
    case 0x28: return d.divisor;
    } else switch (at) {
    case 0x000: return receive();
    case 0x018: {
        const u32 state = (d.nrx ? 0 : FR_RXFE) | (d.ntx == places() ? FR_TXFF : 0) | (d.ntx ? 0 : FR_TXFE) |
                          (d.ntx || d.shifting ? FR_BUSY : 0);
        if (!d.nrx) nothing_waits();
        somebody_takes_the_places();
        return state;
    }
    case 0x024: return d.divisor;
    case 0x028: return d.parts;
    case 0x02c: return d.line;
    case 0x030: return d.control;
    case 0x038: return d.mask;
    case 0x040: return d.raw & d.mask;
    }
    wrong("it reads a register that is not known");
    return 0;
}

void io_write32(volatile void *address, u32 value) {
    const u32 at = which(address);
    d.writes++;
    if (d.dead) return;
    if (at == (aux() ? 0x04u : 0x38u) && d.nlocks == 0) wrong("the interrupts are set without a lock");
    if (aux()) switch (at) {
    case 0x00: case 0x04:
        if (d.line & 0x80) { wrong("the speed was changed"); return; }
        if (at) d.mask = value; else send(value);
        return;
    case 0x0c: d.line = value; return;
    case 0x20: d.control = value; return;
    } else switch (at) {
    case 0x000: send(value); return;
    case 0x030: d.control = value; return;
    case 0x038: d.mask = value; return;
    case 0x044: d.raw &= ~value; return;
    }
    wrong("it writes a register that is not known");
}

u64 timer_now_ns(void) { return d.clock_stands ? 0 : d.now; }

// It counts before timer_init as well, here once in a nanosecond.
u64 timer_get_counter(void) {
    pass(d.counter_takes);
    d.counter_takes = 0;
    break_in(-1);
    return d.now;
}
unsigned smp_cpu_idx_self(void) { return d.cpu; }

// NULL is no lock, but the interrupts alone.
irq_state_t spin_lock_irqsave(spin_lock_t *lock) {
    for (u32 i = 0; lock && i < d.nlocks; i++) if (d.locks[i] == lock) wrong("a lock is taken twice");
    d.locks[d.nlocks++] = lock;
    return d.nlocks;
}

bool spin_trylock_raw(spin_lock_t *lock) {
    if (!d.mmu_on) wrong("a lock is asked for before the MMU is on");
    d.tries++;
    if (d.peer_has_it) return false;
    (void)spin_lock_irqsave(lock);
    return true;
}

void spin_unlock_raw(spin_lock_t *lock) { spin_unlock_irqrestore(lock, d.nlocks); }

// A cache of 64 bytes a line, in front of the record alone.
void dc_cvac(const volatile void *address) {
    const u64 at = (u64)(uintptr_t)address - (u64)(uintptr_t)uart_kept();
    if (!d.mmu_on) wrong("a line is cleaned before the MMU is on");
    if ((uintptr_t)uart_kept() % 64 || at >= sizeof(struct uart_kept)) { wrong("it cleans something else"); return; }
    const u64 line = at / 64, end = sizeof d.way - line * 64;
    memcpy(d.way + line * 64, (const u8 *)uart_kept() + line * 64, end < 64 ? end : 64);
    d.leaves[line] = true;
    d.cleaned++;
}

void dsb_sy(void) {
    for (u32 i = 0; i < sizeof d.leaves; i++) {
        const u32 end = (u32)sizeof d.way - i * 64;
        if (d.leaves[i]) memcpy(d.memory + i * 64, d.way + i * 64, end < 64 ? end : 64);
        d.leaves[i] = false;
    }
}

static bool in_memory(void) { return memcmp(d.memory, uart_kept(), sizeof d.memory) == 0; }

void spin_unlock_irqrestore(spin_lock_t *lock, irq_state_t state) {
    if (state != d.nlocks || d.locks[d.nlocks - 1] != lock) wrong("another lock is given back");
    d.nlocks--;
}

int extinction_mmu_off(void) { return !d.mmu_on; }
int extinction_tx_enter(void) { return d.silenced ? 0 : TOKEN; }
void extinction_tx_exit(int token) { if (token != TOKEN) wrong("another's turn is given back"); }

void *mmu_map_mmio(paddr_t pa, size_t size) {
    if (pa & (PAGE - 1)) wrong("it maps no whole page");
    d.map_pa = pa;
    d.map_size = size;
    return (void *)(uintptr_t)MAPPED_AT;
}

void cons_rx_receive(u8 byte, bool is_break) {
    if (d.nlocks != 1) wrong("a character is handed on without the receiver's lock");
    if (d.ngot < 256) d.got[d.ngot++] = byte | (is_break ? BREAK : 0);
}

// As kernel/cons.c does it: cleared first, and armed for as long as something is left.
void cons_tx_drain_from_irq(void) {
    d.drains++;
    uart_tx_irq_clear();
    while (d.ring && *d.ring && uart_tx_try_putc(*d.ring)) d.ring++;
    uart_tx_irq_set_enabled(d.ring && *d.ring);
}

bool cons_tx_claimed_for_dump(void) { return false; }

// The kernel's way up: the console is taken, mapped, and then the MMU is on.
static bool start(void) {
    const bool taken = uart_use(d.kind, registers(), aux() ? POWER_AT : 0);
    uart_map();
    memcpy(d.memory, uart_kept(), sizeof d.memory);
    d.mmu_on = true;
    return taken;
}

static void started(void) {
    if (!start()) wrong("it was not taken");
    uart_rx_init();
}

// The interrupt controller: for as long as the line is up, and no longer than `most` times.
static u32 serve(u32 most) {
    u32 n = 0;
    for (; n < most && calls(); n++) uart_irq_handler(125, NULL);
    return n;
}

static bool sent(const char *text) {
    pass(1000 * MS);
    return d.nwire == strlen(text) && memcmp(d.wire, text, d.nwire) == 0;
}

static bool got(const char *text) {
    bool same = d.ngot == strlen(text);
    for (u32 i = 0; same && i < d.ngot; i++) same = d.got[i] == (u8)text[i];
    return same;
}

#define CHECK(cond, text) do { if (!why && !(cond)) why = text; } while (0)
// The section sign is two bytes with their highest bit set, as in the banner.
#define LONG "\xc2\xa7 The quick brown fox jumps over the lazy dog, and the lazy dog lies where it lay before."

static const char *no_console(void) {
    const char *why = NULL;
    uart_map();
    d.mmu_on = true;
    uart_rx_init();
    uart_puts("kept\n");
    CHECK(uart_tx_try_putc('!'), "a character is refused");
    uart_tx_irq_set_enabled(true);
    uart_tx_irq_clear();
    CHECK(uart_tx_fifo_empty() && uart_tx_drain_sync(), "it waits for a wire that is not there");
    CHECK(!uart_present() && uart_get_base() == 0 && !uart_hears_breaks() && !uart_rx_path_enabled(), "it is said to be there");
    CHECK(d.accesses == 0 && d.map_size == 0, "something was touched");
    uart_keep((const u8 *)"!", 1);
    CHECK(uart_kept()->written == 7 && memcmp(uart_kept()->text, "kept\r\n!", 7) == 0, "it was not kept");
    return why;
}

static const char *kept_and_then_sent(void) {
    const char *why = NULL;
    uart_puts("one\n");
    CHECK(d.accesses == 0 && !uart_present(), "it was there before it was found");
    CHECK(start(), "it was not taken");
    CHECK(uart_present() && uart_get_base() == MAPPED_AT + registers() % PAGE, "its address is another");
    uart_puts("two\n");
    CHECK(sent("one\r\ntwo\r\n"), "the wire has another text");
    CHECK(d.writes == 10, "it wrote more than the text");
    CHECK(uart_kept()->written == 10 && memcmp(uart_kept()->text, "one\r\ntwo\r\n", 10) == 0, "its memory has another text");
    return why;
}

static const char *firmware_left_it_off(void) {
    const char *why = NULL;
    d.control = 0xc200;             // flow control, and the receiver
    uart_puts("one\n");
    CHECK(start(), "it was not taken");
    CHECK(d.control == 0xc301, "other switches are set");
    CHECK(sent("one\r\n"), "the wire has another text");
    return why;
}

static const char *kept_more_than_fits(void) {
    const char *why = NULL;
    d.character = 300;
    for (u32 i = 0; i < UART_KEPT + 100; i++) uart_putc((char)('a' + i % 23));
    CHECK(start(), "it was not taken");
    pass(1000 * MS);
    CHECK(d.nwire == UART_KEPT, "another number of characters");
    for (u32 i = 0; i < d.nwire; i++) CHECK(d.wire[i] == (char)('a' + (i + 100) % 23), "not the last ones in their order");
    return why;
}

static const char *switched_off(void) {
    const char *why = NULL;
    d.off = true;
    uart_puts("one\n");
    CHECK(!start(), "it was taken");
    CHECK(d.accesses == 1 && d.writes == 0, "more was touched than its switch");
    CHECK(!uart_present() && d.map_size == 0, "it is said to be there");
    uart_puts("two\n");
    CHECK(uart_kept()->written == 10, "it was not kept");
    return why;
}

static const char *does_not_send(void) {
    const char *why = NULL;
    d.control = 1;
    CHECK(!start(), "it was taken");
    CHECK(d.writes == 0 && !uart_present(), "it was written to");
    return why;
}

static const char *open_at_its_speed(void) {
    const char *why = NULL;
    d.line = 0x83;
    uart_puts("one\n");
    CHECK(start(), "it was not taken");
    uart_rx_init();
    CHECK(d.line == 3, "the format is another");
    CHECK(sent("one\r\n"), "the wire has another text");
    return why;
}

static const char *more_than_its_places(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    uart_puts(LONG);
    CHECK(sent(LONG), "the wire has another text");
    return why;
}

static const char *nobody_takes_it(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    hold(true);
    for (u32 i = 0; i < places(); i++) uart_putc('a');
    const u64 from = d.now;
    uart_putc('x');
    CHECK(d.now - from >= 20 * MS && d.now - from < 21 * MS, "it does not wait 20 ms");
    CHECK(d.ntx == places(), "a character is lost that had its place");
    CHECK(uart_kept()->written == places() + 1 && uart_kept()->text[places()] == 'x', "what the wire does not take is not kept");
    const u64 then = d.now;
    uart_puts(LONG);
    CHECK(d.now - then < MS, "each character has a wait of its own");
    CHECK(uart_kept()->written == places() + sizeof LONG, "what the wire does not take is not kept");
    CHECK(!uart_tx_drain_sync() && d.now - then >= 50 * MS, "the end is not waited for any more");
    hold(false);
    pass(100 * MS);
    uart_putc('y');
    // It is well again: with all places taken the next one waits.
    for (u32 i = 0; i < places(); i++) uart_putc('b');
    uart_putc('z');
    CHECK(sent(aux() ? "aaaaaaaaybbbbbbbbz" : "aaaaaaaaaaaaaaaaybbbbbbbbbbbbbbbbz"), "the wire has another text");
    return why;
}

// It goes again, and the ring has sent since and left no place free: a line of the kernel's own waits
// for its places as on any other day.
static const char *own_after_a_stall(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    hold(true);
    for (u32 i = 0; i < places() + 1u; i++) uart_putc('a');
    hold(false);
    for (u32 i = 0; i < 40;) {
        if (uart_tx_try_putc('r')) i++;
        else pass(CHARACTER_NS / 2);
    }
    while (uart_tx_try_putc('r')) {}
    uart_puts(LONG);
    pass(1000 * MS);
    CHECK(d.nwire > sizeof LONG && memcmp(d.wire + d.nwire - (sizeof LONG - 1u), LONG, sizeof LONG - 1u) == 0, "the line is cut or lost");
    return why;
}

// Others are quicker, each time that there is a place, and then once more no longer.
static const char *others_are_quicker(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    d.thieves = 1000000;
    const u64 from = d.now;
    uart_putc('x');
    CHECK(d.now - from < 21 * MS, "it waits for good");
    d.thieves = 3;
    uart_putc('y');
    CHECK(d.thieves == 0, "nobody came in between");
    d.thieves = 0;
    pass(1000 * MS);
    u32 x = 0, y = 0;
    for (u32 i = 0; i < d.nwire; i++) { x += d.wire[i] == 'x'; y += d.wire[i] == 'y'; }
    CHECK(x == 0 && y == 1, "the wire has another text");
    return why;
}

// Another CPU has each place in the whole of a wait: the wire is well, and is waited for again.
static const char *another_cpu_prints(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    for (u32 i = 0; i < places(); i++) uart_putc('a');
    d.beside = true;
    const u64 from = d.now;
    uart_putc('x');
    CHECK(d.now - from >= 20 * MS && d.now - from < 21 * MS, "it does not wait 20 ms");
    d.beside = false;
    CHECK(d.ntx == places(), "there is a place");
    uart_putc('y');
    pass(1000 * MS);
    CHECK(d.nwire > 2 * places() && d.wire[d.nwire - 1] == 'y', "the next one is not waited for");
    return why;
}

// One that died while it was sending. Its lock is asked for, and not for long.
static const char *a_dead_cpu_has_the_lock(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    d.peer_has_it = true;
    uart_puts("all the same");
    CHECK(d.tries >= 12 * 1000 && d.tries <= 12 * 100000, "it asks another number of times");
    CHECK(sent("all the same"), "the wire has another text");
    return why;
}

// What is printed is in memory and not in a cache alone: a line at its end, a unit at once.
static const char *cleaned_to_memory(void) {
    const char *why = NULL;
    d.character = 300;
    uart_puts("before\n");
    CHECK(start(), "it was not taken");
    CHECK(in_memory(), "what was printed before is not there");
    uart_puts("last words\n");
    CHECK(in_memory() && d.cleaned, "a line is not there");
    const u32 before = d.cleaned;
    uart_puts("abc");
    CHECK(d.cleaned == before, "each character is cleaned on its own");
    uart_keep((const u8 *)LONG LONG LONG, 3 * (sizeof LONG - 1));
    CHECK(in_memory(), "a unit is not there");
    CHECK(d.cleaned - before <= 3 * sizeof LONG / 64 + 3, "it cleans more than that");
    // Round the end and further, with units and lines of all lengths, one kind and then the other.
    for (u32 i = 1; !why && uart_kept()->written < 2 * UART_KEPT; i++) {
        uart_keep((const u8 *)LONG LONG LONG, i % 250);
        CHECK(i % 250 == 1 || in_memory(), "a unit is not there on the way round");
    }
    for (u32 i = 1; !why && uart_kept()->written < 5 * UART_KEPT; i++) {
        for (u32 k = 0; k < i % 150; k++) uart_putc(LONG[k % 80]);
        uart_putc('\n');
        CHECK(in_memory(), "a line is not there on the way round");
    }
    return why;
}

// Each of the last places has its byte with its number: that of the record.
static bool mirrored(const u32 *ring) {
    const struct uart_kept *const k = uart_kept();
    for (u64 at = k->written > LOGRING_PLACES ? k->written - LOGRING_PLACES : 0; at < k->written; at++)
        if (ring[at % LOGRING_PLACES] != ((u32)(at / LOGRING_PLACES + 1u) << 8 | (u8)k->text[at % UART_KEPT])) return false;
    return true;
}

// For a painter: all that was printed before it came, and every byte from then on.
static const char *mirrored_for_a_painter(void) {
    const char *why = NULL;
    d.character = 300;
    uart_puts("before\n");
    CHECK(start(), "it was not taken");
    while (uart_kept()->written < 10000) uart_keep((const u8 *)LONG, sizeof LONG - 1);
    const u32 *const ring = uart_mirror();
    CHECK(uart_written() == uart_kept()->written, "another count");
    CHECK(mirrored(ring), "what was printed before is not there");
    uart_puts("a line\n");
    CHECK(mirrored(ring), "a character is not there");
    uart_keep((const u8 *)LONG LONG LONG, 3 * (sizeof LONG - 1));
    CHECK(mirrored(ring), "a unit is not there");
    CHECK(uart_mirror() == ring && mirrored(ring), "a second reader has another");
    while (uart_kept()->written < 40000) uart_keep((const u8 *)LONG, sizeof LONG - 1);
    CHECK(mirrored(ring), "it is not there on the way round");
    return why;
}

static const char *mirrored_from_the_first_byte(void) {
    const char *why = NULL;
    uart_puts("before\n");
    CHECK(start(), "it was not taken");
    const u32 *const ring = uart_mirror();
    uart_puts("\xc2\xa7!");
    CHECK(mirrored(ring), "it is not all there");
    for (u32 i = (u32)uart_kept()->written; i < LOGRING_PLACES; i++) CHECK(ring[i] == 0, "a place says that it was printed");
    return why;
}

static const char *kept_as_a_test_stalls_it(void) {
    const char *why = NULL;
    started();
    uart_keep((const u8 *)"one", 3);
    uart_test_tx_stall(true);
    uart_keep((const u8 *)"four", 4);
    CHECK(!uart_tx_try_putc('x'), "a line that stands takes one");
    uart_test_tx_stall(false);
    uart_keep((const u8 *)"5", 1);
    CHECK(uart_kept()->written == 4 && memcmp(uart_kept()->text, "one5", 4) == 0, "the record has another text");
    CHECK(uart_test_kept_aside() == 4, "it is not counted");
    return why;
}

// Its line may be another device's, and nobody serves it for us.
static const char *a_console_without_a_line(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    d.ring = LONG;
    u32 on = 0;
    for (u32 i = 0; i < 1000 && *d.ring; i++) { cons_tx_drain_from_irq(); on |= d.mask; pass(CHARACTER_NS); }
    CHECK(on == 0 && d.mask == 0, "an interrupt is on");
    CHECK(sent(LONG), "the wire has another text");
    return why;
}

static const char *nobody_takes_it_and_no_clock(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    d.clock_stands = true;
    hold(true);
    for (u32 i = 0; i < places(); i++) uart_putc('a');
    uart_puts("many more");
    CHECK(!uart_tx_drain_sync(), "it says that all is out");
    CHECK(d.accesses > 1u << 23, "it does not wait");
    CHECK(d.accesses <= (1u << 24) + 100, "it looks too often");
    // It moves again: the next wait is a whole one.
    hold(false);
    pass(1000 * MS);
    uart_putc('b');
    CHECK(d.shifting, "a character is lost though there is room");
    hold(true);
    for (u32 i = 0; i < places(); i++) uart_putc('c');
    hold(false);
    uart_putc('d');
    CHECK(sent(aux() ? "aaaaaaaabccccccccd" : "aaaaaaaaaaaaaaaabccccccccccccccccd"), "the wire has another text");
    return why;
}

static const char *does_not_wait(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    hold(true);
    const u32 before = d.accesses;
    u32 n = 0;
    while (n < 20 && uart_tx_try_putc((char)('a' + n))) n++;
    CHECK(n == places(), "it takes another number");
    CHECK(d.accesses - before <= 2 * n + 1, "it waited");
    CHECK(!uart_tx_fifo_empty(), "it is said to be empty");
    CHECK(uart_kept()->written == 0, "what is only sent is kept, and so twice");
    hold(false);
    CHECK(sent(aux() ? "abcdefgh" : "abcdefghijklmnop"), "the wire has another text");
    CHECK(uart_tx_fifo_empty(), "it is said not to be empty");
    return why;
}

static const char *until_the_last_is_out(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    uart_puts("all of it");
    CHECK(uart_tx_drain_sync(), "it does not see the end");
    CHECK(d.nwire == 9, "the last one is not out");
    hold(true);
    uart_putc('x');
    const u64 from = d.now;
    CHECK(!uart_tx_drain_sync(), "it says that all is out");
    CHECK(d.now - from >= 50 * MS && d.now - from < 51 * MS, "it does not wait 50 ms");
    // That the end did not come says nothing of a place: the next character waits for its own.
    while (d.ntx < places()) uart_putc('x');
    CHECK(!uart_tx_drain_sync(), "it says that all is out");
    const u64 then = d.now;
    uart_putc('y');
    CHECK(d.now - then >= 20 * MS, "the wire was given up by a wait for its end");
    return why;
}

// A line of 115200 baud: nearly all of the time is the wait, whatever comes in between.
static const char *slow(const char *also) {
    const char *why = NULL;
    const u64 from = d.now, was = uart_waited();
    d.breaks_in = also;
    uart_puts(LONG);
    uart_puts(LONG);
    CHECK(!d.breaks_in, "nothing came in between");
    CHECK(uart_waited() - was <= d.now - from, "more is counted than went by");
    CHECK(uart_waited() - was >= (d.now - from) / 100 * 99, "it is not all counted");
    CHECK(d.now - from > 2 * (strlen(LONG) - places()) * CHARACTER_NS * 9 / 10, "the line is not slow");
    return why;
}

static const char *what_the_wire_takes(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    uart_puts("short");
    CHECK(uart_waited() == 0, "a character that finds room is a wait");
    pass(1000 * MS);
    return why ? why : slow(NULL);
}

static const char *what_it_takes_before_timer_init(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    d.clock_stands = true;
    return why ? why : slow(NULL);
}

static const char *a_wait_inside_a_wait(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    for (int at = -1; at < 4 && !why; at++) {
        pass(1000 * MS);
        d.breaks_at = at;
        why = slow("an interrupt, and it has to wait for its places too");
    }
    return why;
}

static const char *another_cpu_waits(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    d.cpu = 1;
    uart_puts(LONG);
    CHECK(uart_waited() == 0, "another CPU's wait is counted");
    return why;
}

static const char *what_a_standing_wire_takes(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    hold(true);
    while (d.ntx < places()) uart_putc('x');
    CHECK(uart_waited() == 0, "a character that finds room is a wait");
    d.counter_takes = MS;           // the deadline may not begin before the count does
    uart_putc('x');
    const u64 one = uart_waited();
    CHECK(one >= 20 * MS && one < 21 * MS, "the wait for room is not counted, or not once");
    uart_puts("many more");
    CHECK(uart_waited() == one, "a look at a wire that was given up is a wait");
    CHECK(!uart_tx_drain_sync(), "it says that all is out");
    CHECK(uart_waited() - one >= 50 * MS && uart_waited() - one < 51 * MS, "the wait for the end is not counted, or not once");
    return why;
}

static const char *another_cpu_is_dying(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    d.silenced = true;
    uart_puts("not this");
    d.silenced = false;
    uart_puts("this");
    CHECK(sent("this"), "the wire has another text");
    return why;
}

static const char *what_firmware_set_stays(void) {
    const char *why = NULL;
    // Hardware flow control, and the receiver off.
    d.control = aux() ? 0x0e : 0xc100;
    d.raw = RIS_RX | RIS_TX | RIS_RT;
    CHECK(start(), "it was not taken");
    CHECK(!uart_rx_path_enabled(), "it is said to receive");
    uart_rx_init();
    CHECK(d.control == (aux() ? 0x0fu : 0xc301u), "other switches are set");
    CHECK(d.mask == (aux() ? 0x0du : RIS_RX | RIS_RT), "other interrupts are on");
    CHECK(uart_rx_path_enabled(), "it is said not to receive");
    CHECK(!calls(), "an old interrupt is still there");
    return why;
}

// Its speed and the rest, as they were before we wrote to it: here with the speed's registers
// open, or off.
static const char *what_firmware_had(void) {
    const char *why = NULL;
    const u32 control = d.control = aux() ? 2 : 0xc200, line = d.line = aux() ? 0x83 : 0x70;
    d.divisor = aux() ? 541 : 26;
    d.parts = 3;
    CHECK(start(), "it was not taken");
    CHECK(d.control != control || d.line != line, "it is as it was");
    const struct uart_found *const f = uart_found();
    CHECK((f->kind == UART_AUX) == aux(), "another kind of port is told");
    CHECK(f->control == control, "another control register is told");
    CHECK(f->line == line, "another form of a character is told");
    CHECK(f->divisor == d.divisor && f->parts == (aux() ? 0u : 3u), "another speed is told");
    return why;
}

static const char *receives(void) {
    const char *why = NULL;
    started();
    CHECK(!calls(), "it calls for nothing");
    come("a\xff\r");
    CHECK(serve(3) == 1, "it is not served in one turn");
    CHECK(got("a\xff\r"), "the characters are others");
    come("bcdefgh");
    serve(3);
    CHECK(got("a\xff\rbcdefgh"), "the second ones are others");
    CHECK(!calls() && !d.drains, "the other half was served");
    return why;
}

// A key that was pressed before we listen. The interrupt that it raised is gone or was never on.
static const char *pressed_before(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    comes('a');
    d.raw = 0;
    uart_rx_init();
    CHECK(got("a"), "it is lost or not read");
    CHECK(!calls(), "it calls for nothing");
    come("b");
    serve(3);
    CHECK(got("ab"), "nothing is heard any more");
    return why;
}

static const char *a_break(void) {
    const char *why = NULL;
    started();
    CHECK(uart_hears_breaks() == !aux(), "it says the wrong thing of breaks");
    comes('a');
    comes(aux() ? 0 : BREAK);
    comes('b');
    serve(3);
    CHECK(d.ngot == 3 && d.got[0] == 'a' && d.got[2] == 'b', "the characters are others");
    CHECK(d.got[1] == (aux() ? 0 : BREAK), "the break is another");
    return why;
}

static const char *one_more_at_the_end(void) {
    const char *why = NULL;
    started();
    come("ab");
    d.late = "c";
    CHECK(serve(3) == 2, "the last one does not call");
    CHECK(got("abc"), "the characters are others");
    return why;
}

static const char *it_never_ends(void) {
    const char *why = NULL;
    started();
    d.endless = true;
    come("e");
    uart_irq_handler(125, NULL);
    CHECK(d.ngot == 64, "it takes another number in a turn");
    CHECK(calls(), "what is left does not call");
    return why;
}

static const char *not_asked_for(void) {
    const char *why = NULL;
    CHECK(start(), "it was not taken");
    d.control |= aux() ? 1 : 1u << 9;
    come("ab");
    uart_irq_handler(125, NULL);
    CHECK(d.ngot == 0 && d.drains == 0, "it serves what is not on");
    return why;
}

static const char *sends_by_interrupt(void) {
    const char *why = NULL;
    started();
    d.ring = LONG;
    cons_tx_drain_from_irq();
    CHECK(d.mask == (aux() ? 0x0fu : RIS_RX | RIS_TX | RIS_RT), "the interrupts are others while it sends");
    come("in");
    for (u32 i = 0; i < 1000 && (*d.ring || calls()); i++) { pass(CHARACTER_NS / 2); serve(2); }
    CHECK(sent(LONG), "the wire has another text");
    CHECK(got("in"), "the characters are others");
    CHECK(d.mask == (aux() ? 0x0du : RIS_RX | RIS_RT), "the interrupts are others at the end");
    CHECK(!calls(), "it calls for nothing");
    uart_tx_irq_set_enabled(true);
    uart_tx_irq_set_enabled(false);
    CHECK(d.mask == (aux() ? 0x0du : RIS_RX | RIS_RT), "the receiver's interrupt is lost");
    return why;
}

static const char *dead(u32 answer) {
    const char *why = NULL;
    started();
    d.dead = true;
    d.answer = answer;
    const u64 from = d.now;
    uart_irq_handler(125, NULL);
    CHECK(d.ngot <= 64, "it takes too much in a turn");
    uart_putc('x');
    (void)uart_tx_try_putc('x');
    (void)uart_tx_drain_sync();
    CHECK(d.now - from < 80 * MS, "it takes too long");
    return why;
}
static const char *all_ones(void) { return dead(0xffffffffu); }
static const char *all_zeros(void) { return dead(0); }

#define BOTH (-1)
static const struct { const char *name; const char *(*it)(void); int only; } cases[] = {
    { "no_console", no_console, BOTH },
    { "kept_and_then_sent", kept_and_then_sent, BOTH },
    { "firmware_left_it_off", firmware_left_it_off, UART_PL011 },
    { "kept_more_than_fits", kept_more_than_fits, BOTH },
    { "switched_off", switched_off, UART_AUX },
    { "does_not_send", does_not_send, UART_AUX },
    { "open_at_its_speed", open_at_its_speed, UART_AUX },
    { "more_than_its_places", more_than_its_places, BOTH },
    { "nobody_takes_it", nobody_takes_it, BOTH },
    { "own_after_a_stall", own_after_a_stall, BOTH },
    { "others_are_quicker", others_are_quicker, BOTH },
    { "another_cpu_prints", another_cpu_prints, BOTH },
    { "a_dead_cpu_has_the_lock", a_dead_cpu_has_the_lock, BOTH },
    { "cleaned_to_memory", cleaned_to_memory, BOTH },
    { "mirrored_for_a_painter", mirrored_for_a_painter, BOTH },
    { "mirrored_from_the_first_byte", mirrored_from_the_first_byte, BOTH },
    { "kept_as_a_test_stalls_it", kept_as_a_test_stalls_it, BOTH },
    { "a_console_without_a_line", a_console_without_a_line, BOTH },
    { "nobody_takes_it_and_no_clock", nobody_takes_it_and_no_clock, BOTH },
    { "does_not_wait", does_not_wait, BOTH },
    { "until_the_last_is_out", until_the_last_is_out, BOTH },
    { "another_cpu_is_dying", another_cpu_is_dying, BOTH },
    { "what_firmware_set_stays", what_firmware_set_stays, BOTH },
    { "what_firmware_had", what_firmware_had, BOTH },
    { "pressed_before", pressed_before, BOTH },
    { "receives", receives, BOTH },
    { "a_break", a_break, BOTH },
    { "what_the_wire_takes", what_the_wire_takes, BOTH },
    { "what_it_takes_before_timer_init", what_it_takes_before_timer_init, BOTH },
    { "a_wait_inside_a_wait", a_wait_inside_a_wait, BOTH },
    { "another_cpu_waits", another_cpu_waits, BOTH },
    { "what_a_standing_wire_takes", what_a_standing_wire_takes, BOTH },
    { "one_more_at_the_end", one_more_at_the_end, BOTH },
    { "it_never_ends", it_never_ends, BOTH },
    { "not_asked_for", not_asked_for, BOTH },
    { "sends_by_interrupt", sends_by_interrupt, BOTH },
    { "all_ones", all_ones, BOTH },
    { "all_zeros", all_zeros, BOTH },
};

int main(void) {
    int bad = 0;
    for (u32 i = 0; i < 2 * sizeof(cases) / sizeof(cases[0]); i++) {
        const u32 n = i / 2;
        const enum uart_kind kind = i % 2 ? UART_AUX : UART_PL011;
        const char *const of = kind == UART_AUX ? "aux" : "pl011";
        if (cases[n].only != BOTH && cases[n].only != (int)kind) continue;
        fflush(stdout);
        const pid_t child = fork();
        if (child < 0) return 2;
        if (child == 0) {
            // Of its own CPU time: how busy the machine is says nothing about the driver.
            const struct rlimit cpu = { .rlim_cur = 8, .rlim_max = 9 };
            if (setrlimit(RLIMIT_CPU, &cpu) != 0) _exit(2);
            d.kind = kind;
            d.character = CHARACTER_NS;
            d.now = 5 * MS;
            d.control = kind == UART_AUX ? 3 : 0x301;
            d.line = 3;
            const char *why = cases[n].it();
            if (!why) why = d.wrong;
            if (!why && d.nlocks) why = "a lock is still held";
            printf("%s %s %s%s%s\n", why ? "FAIL" : "ok  ", of, cases[n].name, why ? ": " : "", why ? why : "");
            fflush(stdout);
            _exit(why != NULL);
        }
        int status = 0;
        waitpid(child, &status, 0);
        if (WIFSIGNALED(status)) printf("FAIL %s %s: %s\n", of, cases[n].name, WTERMSIG(status) == SIGXCPU ? "it does not end" : "it was killed");
        else if (WEXITSTATUS(status) > 1) printf("FAIL %s %s: it ends with %d\n", of, cases[n].name, WEXITSTATUS(status));
        bad += status != 0;
    }
    printf("%d bad\n", bad);
    return bad != 0;
}
