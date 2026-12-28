// arch/arm64/uart.c against two UARTs that are made up here, for tools/test-uart.py.
//
// They are what the manuals and the drivers of others say of them: 16 places each way and
// interrupts that are latched for the PL011, 8 places and levels for the AUX UART. Each access
// takes 100 ns of the clock, a character 87 us. The registers answer at their own address
// until the MMU is on, and then where they were mapped. Each case is a process of its own,
// for the driver keeps what it was told.
#include <signal.h>
#include <stdio.h>
#include <string.h>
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
    // The device: CR or CNTL, IMSC or IER, LCR, the PL011's latches.
    u32 control, mask, line, raw;
    u8 tx[16], shifter;
    u32 ntx;
    bool shifting;
    u64 out_at;
    u32 rx[16], nrx;
    // The machine around it.
    bool mmu_on;
    u64 now, map_pa, map_size;
    const void *locks[4];
    u32 nlocks;
    const char *ring;               // the console's, on its way out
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
    d.raw |= RIS_RX;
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

// Whether its interrupt line is up.
static bool calls(void) {
    if (!aux()) return (d.raw & d.mask) != 0;
    return (d.mask & 12) == 12 && (((d.mask & 1) && d.nrx) || ((d.mask & 2) && d.ntx < places()));
}

// Which register: the offset, or POWER.
#define POWER 0x1000u
static u32 which(const volatile void *address) {
    u64 at = (u64)(uintptr_t)address;
    pass(ACCESS_NS);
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
        return state;
    }
    case 0x20: return d.control;
    } else switch (at) {
    case 0x000: return receive();
    case 0x018: {
        const u32 state = (d.nrx ? 0 : FR_RXFE) | (d.ntx == places() ? FR_TXFF : 0) | (d.ntx ? 0 : FR_TXFE) |
                          (d.ntx || d.shifting ? FR_BUSY : 0);
        if (!d.nrx) nothing_waits();
        return state;
    }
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

irq_state_t spin_lock_irqsave(spin_lock_t *lock) {
    for (u32 i = 0; i < d.nlocks; i++) if (d.locks[i] == lock) wrong("a lock is taken twice");
    d.locks[d.nlocks++] = lock;
    return d.nlocks;
}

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
    hold(false);
    pass(100 * MS);
    uart_putc('y');
    CHECK(sent(aux() ? "aaaaaaaay" : "aaaaaaaaaaaaaaaay"), "the wire has another text");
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
    CHECK(uart_kept()->written == n, "its memory has another number");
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
    { "nobody_takes_it_and_no_clock", nobody_takes_it_and_no_clock, BOTH },
    { "does_not_wait", does_not_wait, BOTH },
    { "until_the_last_is_out", until_the_last_is_out, BOTH },
    { "another_cpu_is_dying", another_cpu_is_dying, BOTH },
    { "what_firmware_set_stays", what_firmware_set_stays, BOTH },
    { "receives", receives, BOTH },
    { "a_break", a_break, BOTH },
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
            alarm(8);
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
        if (WIFSIGNALED(status)) printf("FAIL %s %s: %s\n", of, cases[n].name, WTERMSIG(status) == SIGALRM ? "it does not end" : "it was killed");
        else if (WEXITSTATUS(status) > 1) printf("FAIL %s %s: it ends with %d\n", of, cases[n].name, WEXITSTATUS(status));
        bad += status != 0;
    }
    printf("%d bad\n", bad);
    return bad != 0;
}
