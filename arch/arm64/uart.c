// See uart.h. The interrupt side of the driver begins with uart_rx_init.
//
// PL011 register layout (PrimeCell UART Technical Reference Manual, ARM
// DDI 0183, sections 3.3.x):
//   +0x000  DR     Data Register (write to send, read to receive).
//   +0x004  RSR    Receive Status / Error Clear.
//   +0x018  FR     Flag Register. Bit 5 = TXFF (TX FIFO full / TX busy).
//   +0x024  IBRD   Integer Baud Rate Divisor.
//   +0x028  FBRD   Fractional Baud Rate Divisor.
//   +0x02C  LCR_H  Line Control Register.
//   +0x030  CR     Control Register.
//
// The AUX UART of the BCM2835 and its successors ("mini UART"; BCM2711 ARM Peripherals,
// section 2.2, whose bits 0 and 1 of IER are the wrong way round), from its data register:
//   +0x000  IO     Data (write to send, read to receive).
//   +0x004  IER    Interrupt Enable. Levels: nothing has to be cleared.
//   +0x00C  LCR    Line Control. Bit 7 turns IO and IER into the speed's registers.
//   +0x014  LSR    Line Status.
//   +0x020  CNTL   The receiver's and the transmitter's switches.
// It reports no break and no framing error, and its speed follows the core's clock.
//
// Speed and format are left as firmware set them.

#include "uart.h"

#include "cache.h"
#include "mmio.h"
#include "mmu.h"
#include "timer.h"   // timer_now_ns() -- the bounded TX-spin wall-clock deadline

#include <stdint.h>
#include <thylacine/cons.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>

#define PL011_DR    0x000
#define PL011_FR    0x018
#define PL011_FR_TXFF  (1u << 5)   // TX FIFO full / busy
#define PL011_FR_BUSY  (1u << 3)   // a character is still in the shift register

// A-4c-1: RX-side register layout (ARM DDI 0183 PrimeCell PL011 TRM).
#define PL011_FR_RXFE     (1u << 4)    // RX FIFO empty
#define PL011_DR_BE       (1u << 10)   // break error flag in a DR read
#define PL011_IMSC        0x038        // interrupt mask set/clear
#define PL011_ICR         0x044        // interrupt clear (write-1-to-clear)
#define PL011_IMSC_RXIM   (1u << 4)    // RX interrupt mask
#define PL011_IMSC_RTIM   (1u << 6)    // RX-timeout interrupt mask
#define PL011_ICR_RXIC    (1u << 4)    // clear RX interrupt
#define PL011_ICR_RTIC    (1u << 6)    // clear RX-timeout interrupt
#define PL011_IBRD        0x024        // the speed: the clock is divided by 16 times this
#define PL011_FBRD        0x028        // and 64ths of it
#define PL011_LCR_H       0x02C        // the form of a character
#define PL011_CR          0x030        // control register (UARTEN/TXE/RXE)
#define PL011_CR_UARTEN   (1u << 0)    // UART master enable
#define PL011_CR_RXE      (1u << 9)    // receive enable

// #75 / P1-F: TX-side register layout (ARCH section 23.5.2).
#define PL011_MIS         0x040        // masked interrupt status
#define PL011_MIS_TXMIS   (1u << 5)    // TX interrupt (masked) pending
#define PL011_IMSC_TXIM   (1u << 5)    // TX interrupt mask
#define PL011_ICR_TXIC    (1u << 5)    // clear TX interrupt
#define PL011_CR_TXE      (1u << 8)    // transmit enable
#define PL011_FR_TXFE     (1u << 7)    // TX FIFO empty

#define AUX_IO            0x000
#define AUX_IER           0x004
#define AUX_IER_RX        (1u << 0)
#define AUX_IER_TX        (1u << 1)
#define AUX_IER_NEEDED    (3u << 2)    // neither interrupts without these
#define AUX_LCR           0x00C
#define AUX_LCR_SPEED     (1u << 7)
#define AUX_LSR           0x014
#define AUX_LSR_BYTE      (1u << 0)    // one waits to be read
#define AUX_LSR_ROOM      (1u << 5)    // the TX FIFO takes at least one
#define AUX_LSR_SENT      (1u << 6)    // the TX FIFO is empty, and the last character out
#define AUX_CNTL          0x020
#define AUX_CNTL_RX       (1u << 0)
#define AUX_CNTL_TX       (1u << 1)
#define AUX_BAUD          0x028
#define AUX_POWER_UART    (1u << 0)

_Static_assert(PL011_ICR + 4u == UART_PL011_SPAN, "the last register that the driver touches");
_Static_assert(AUX_BAUD + 4u == UART_AUX_SPAN, "the last register that the driver touches");
_Static_assert(PL011_DR == AUX_IO, "a character is written to the first register of both");

// Two addresses of the one console, 0 without one: its registers' own, for the time before
// the MMU is on, and theirs in the vmalloc range. Both are written before that moment, so
// that no store is on its way past the cache when it comes.
//
// `volatile`: the self-test below puts another address here and back.
static uintptr_t g_uart_pa;
static volatile uintptr_t g_uart_base;
static enum uart_kind g_uart_kind;
static struct uart_found g_uart_found;

static uintptr_t wire(void) {
    return extinction_mmu_off() ? g_uart_pa : g_uart_base;
}

#define KEPT_LINE 64u                 // bytes of a cache's line; a longer one is cleaned whole
static struct uart_kept g_kept __attribute__((aligned(KEPT_LINE)));

// The last of the same bytes once more, each with its number (logscreen.h): `written` says what
// was given out and not what is there. Nothing goes in before somebody reads it.
static u32 g_mirror[LOGRING_PLACES];
static bool g_mirrored;

// Before the MMU is on one CPU runs, and an exclusive to Device memory may never complete.
//
// With it on the bytes lie in a cache, and a board that stops and is reset leaves them there:
// the last lines, which say why. So they are cleaned to memory, whole units at once and single
// characters at the end of a line, the text's or the cache's.
static void keep(const char *b, uint32_t n) {
    if (n == 0) return;
    const bool alone = extinction_mmu_off();
    uint64_t at;
    if (alone) {
        at = g_kept.written;
        g_kept.written = at + n;
    } else {
        at = __atomic_fetch_add(&g_kept.written, (uint64_t)n, __ATOMIC_RELAXED);
    }
    if (at == 0) {
        static const char mark[] = "THYLOG 1";
        for (uint32_t i = 0; i < sizeof(g_kept.mark); i++) g_kept.mark[i] = mark[i];
        g_kept.size = UART_KEPT;
    }
    for (uint32_t i = 0; i < n; i++) g_kept.text[(at + i) % UART_KEPT] = b[i];
    if (alone) return;
    if (__atomic_load_n(&g_mirrored, __ATOMIC_RELAXED))
        for (uint32_t i = 0; i < n; i++) logring_put(g_mirror, at + i, b[i]);
    for (uint32_t i = 0; i < n; ) {
        const uint32_t from = (uint32_t)((at + i) % UART_KEPT);
        uint32_t to = from + KEPT_LINE - (uint32_t)((uintptr_t)&g_kept.text[from] % KEPT_LINE);
        if (to > UART_KEPT) to = UART_KEPT;                  // the text's end is not a line's
        if (n == 1 && *b != '\n' && to != from + 1u) return;
        dc_cvac(&g_kept.text[from]);
        i += to - from;
    }
    dc_cvac(&g_kept.written);
    dsb_sy();
}

const struct uart_kept *uart_kept(void) {
    return &g_kept;
}

uint64_t uart_written(void) {
    return __atomic_load_n(&g_kept.written, __ATOMIC_RELAXED);
}

const u32 *uart_mirror(void) {
    if (g_mirrored) return g_mirror;
    const uint64_t end = g_kept.written;
    for (uint64_t at = end > LOGRING_PLACES ? end - LOGRING_PLACES : 0; at < end; at++) logring_put(g_mirror, at, g_kept.text[at % UART_KEPT]);
    __atomic_store_n(&g_mirrored, true, __ATOMIC_RELAXED);
    return g_mirror;
}

void uart_map(void) {
    if (!g_uart_pa) return;
    const uintptr_t in_page = g_uart_pa & (PAGE_SIZE - 1);
    const uintptr_t span = g_uart_kind == UART_AUX ? UART_AUX_SPAN : UART_PL011_SPAN;
    g_uart_base = (uintptr_t)mmu_map_mmio((paddr_t)(g_uart_pa - in_page), in_page + span) + in_page;
}

bool uart_present(void) {
    return g_uart_base != 0;
}

bool uart_hears_breaks(void) {
    return uart_present() && g_uart_kind == UART_PL011;
}

uintptr_t uart_get_base(void) {
    return g_uart_base;
}

const struct uart_found *uart_found(void) {
    return &g_uart_found;
}

// Fixed-form accesses (mmio.h): a trapped UART access must carry a valid
// instruction syndrome for the hypervisor to emulate it. For a polled-on-flag
// UART the FR-poll loop preserves the order, so no explicit barriers here.
static inline void mmio_write32(uintptr_t base, uintptr_t off, uint32_t val) {
    io_write32((volatile void *)(base + off), val);
}

static inline uint32_t mmio_read32(uintptr_t base, uintptr_t off) {
    return io_read32((const volatile void *)(base + off));
}

// What the two kinds do differently.

static bool tx_room(uintptr_t base) {
    if (g_uart_kind == UART_AUX) return (mmio_read32(base, AUX_LSR) & AUX_LSR_ROOM) != 0u;
    return (mmio_read32(base, PL011_FR) & PL011_FR_TXFF) == 0u;
}

// Room and the character are one step: what comes in between, the ring's interrupt or another
// CPU, may take the last place. A CPU that dies in here holds the lock itself, so it is asked
// for a moment and no longer; a character lost is the worst of going on without it.
static spin_lock_t g_uart_tx_lock = SPIN_LOCK_INIT;
#define UART_TX_LOCK_TRIES 10000u
static uint32_t g_uart_put;     // characters that the wire took: whether it moves
static bool g_uart_given_up;    // a whole wait for room, and nothing left in all of it

static bool tx_offer(uintptr_t base, char c) {
    const bool alone = extinction_mmu_off();
    bool held = false;
    irq_state_t s = 0;
    if (!alone) {
        s = spin_lock_irqsave(NULL);
        for (uint32_t i = 0; !held && i < UART_TX_LOCK_TRIES; i++) held = spin_trylock_raw(&g_uart_tx_lock);
    }
    const bool room = tx_room(base);
    if (room) {
        mmio_write32(base, PL011_DR, (uint32_t)(unsigned char)c);
        __atomic_store_n(&g_uart_put, __atomic_load_n(&g_uart_put, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED);
        // It moves again, whoever's this one was: the ring's do not wait and would not say so.
        if (__atomic_load_n(&g_uart_given_up, __ATOMIC_RELAXED)) __atomic_store_n(&g_uart_given_up, false, __ATOMIC_RELAXED);
    }
    if (held) spin_unlock_raw(&g_uart_tx_lock);
    if (!alone) spin_unlock_irqrestore(NULL, s);
    return room;
}

static bool tx_all_sent(uintptr_t base) {
    if (g_uart_kind == UART_AUX) return (mmio_read32(base, AUX_LSR) & AUX_LSR_SENT) != 0u;
    return (mmio_read32(base, PL011_FR) & (PL011_FR_TXFE | PL011_FR_BUSY)) == PL011_FR_TXFE;
}

// The next byte that has come, and whether it was a break. False when none waits.
static bool rx_take(uintptr_t base, uint8_t *byte, bool *is_break) {
    if (g_uart_kind == UART_AUX) {
        if (!(mmio_read32(base, AUX_LSR) & AUX_LSR_BYTE)) return false;
        *byte = (uint8_t)(mmio_read32(base, AUX_IO) & 0xffu);
        *is_break = false;
        return true;
    }
    if (mmio_read32(base, PL011_FR) & PL011_FR_RXFE) return false;
    const uint32_t dr = mmio_read32(base, PL011_DR);
    *byte = (uint8_t)(dr & 0xffu);
    *is_break = (dr & PL011_DR_BE) != 0u;
    return true;
}

// Interrupts, as a set of these.
#define UART_IRQ_RX (1u << 0)
#define UART_IRQ_TX (1u << 1)

static uint32_t irq_pending(uintptr_t base) {
    uint32_t set = 0;
    if (g_uart_kind == UART_AUX) {
        const uint32_t on = mmio_read32(base, AUX_IER), lsr = mmio_read32(base, AUX_LSR);
        if ((on & AUX_IER_RX) && (lsr & AUX_LSR_BYTE)) set |= UART_IRQ_RX;
        if ((on & AUX_IER_TX) && (lsr & AUX_LSR_ROOM)) set |= UART_IRQ_TX;
        return set;
    }
    const uint32_t mis = mmio_read32(base, PL011_MIS);
    if (mis & (PL011_IMSC_RXIM | PL011_IMSC_RTIM)) set |= UART_IRQ_RX;
    if (mis & PL011_MIS_TXMIS) set |= UART_IRQ_TX;
    return set;
}

// ICR is write-1-to-clear, NOT a read-modify-write, so this needs no lock.
static void irq_clear(uintptr_t base, uint32_t set) {
    if (g_uart_kind == UART_AUX) return;
    mmio_write32(base, PL011_ICR, ((set & UART_IRQ_RX) ? PL011_ICR_RXIC | PL011_ICR_RTIC : 0u) |
                                  ((set & UART_IRQ_TX) ? PL011_ICR_TXIC : 0u));
}

// The receiver or the transmitter, or both; what else firmware set stays.
static void switch_on(uintptr_t base, uint32_t set) {
    if (g_uart_kind == UART_AUX) {
        mmio_write32(base, AUX_CNTL, mmio_read32(base, AUX_CNTL) | ((set & UART_IRQ_RX) ? AUX_CNTL_RX : 0u) |
                                     ((set & UART_IRQ_TX) ? AUX_CNTL_TX : 0u));
        return;
    }
    mmio_write32(base, PL011_CR, mmio_read32(base, PL011_CR) | PL011_CR_UARTEN | ((set & UART_IRQ_RX) ? PL011_CR_RXE : 0u) |
                                 ((set & UART_IRQ_TX) ? PL011_CR_TXE : 0u));
}

static void wire_putc(char c);

bool uart_use(enum uart_kind kind, paddr_t pa, paddr_t power) {
    if (kind == UART_AUX) {
        // While it is off its registers are not there.
        if (!(mmio_read32((uintptr_t)power, 0) & AUX_POWER_UART)) return false;
        if (!(mmio_read32((uintptr_t)pa, AUX_CNTL) & AUX_CNTL_TX)) return false;
        const uint32_t lcr = mmio_read32((uintptr_t)pa, AUX_LCR);
        g_uart_found = (struct uart_found){ .kind = kind, .control = mmio_read32((uintptr_t)pa, AUX_CNTL), .line = lcr,
                                            .divisor = mmio_read32((uintptr_t)pa, AUX_BAUD) };
        if (lcr & AUX_LCR_SPEED) mmio_write32((uintptr_t)pa, AUX_LCR, lcr & ~AUX_LCR_SPEED);
    } else {
        // Firmware that has no use for it leaves it off, and then nothing ever leaves its FIFO.
        const uint32_t cr = mmio_read32((uintptr_t)pa, PL011_CR), on = PL011_CR_UARTEN | PL011_CR_TXE;
        g_uart_found = (struct uart_found){ .kind = kind, .control = cr, .line = mmio_read32((uintptr_t)pa, PL011_LCR_H),
                                            .divisor = mmio_read32((uintptr_t)pa, PL011_IBRD), .parts = mmio_read32((uintptr_t)pa, PL011_FBRD) };
        if ((cr & on) != on) mmio_write32((uintptr_t)pa, PL011_CR, cr | on);
    }
    g_uart_kind = kind;
    g_uart_pa = (uintptr_t)pa;
    const uint64_t end = g_kept.written;
    for (uint64_t i = end > UART_KEPT ? end - UART_KEPT : 0; i < end; i++) wire_putc(g_kept.text[i % UART_KEPT]);
    return true;
}

// g_uart_rx_lock serializes the RX FIFO drain. Lock order g_uart_rx_lock
// -> g_cons.lock (cons_rx_receive, called under it, takes g_cons.lock); nothing
// holding g_cons.lock takes it.
//
// Vote 73 (operator, 2026-11-05) retired the #174 pause. RX is never masked for
// back-pressure: a masked PL011 leaves a BREAK and a Ctrl-C unread in its FIFO
// for as long as nobody reads the console (QEMU's PL011 takes a break into the
// FIFO whatever its depth, and masking only gates the IRQ). The drain hands
// every byte to cons_rx_receive, which never refuses; what the line discipline
// cannot take waits in the console's bounded side queue (kernel/cons.c). The
// #129 holdback, the pause latch and the reader's pump went with it.
static spin_lock_t g_uart_rx_lock = SPIN_LOCK_INIT;

// #75: IMSC is a SHARED read-modify-write register -- the RX bring-up unmasks
// RXIM|RTIM, and the TX path (cons.c, under its own ring lock) masks TXIM. Two different outer locks doing RMW on one register lose
// updates (a dropped TXIM re-arm is a silently wedged console; a dropped RXIM
// unmask is a dead keyboard). g_uart_imsc_lock serializes EVERY IMSC RMW. It is
// a pure LEAF -- it takes nothing and is only ever held across two MMIO
// accesses -- so nesting it inside either outer lock introduces no cycle.
static spin_lock_t g_uart_imsc_lock = SPIN_LOCK_INIT;

static void uart_imsc_update(uint32_t set, uint32_t clear) {
    irq_state_t s = spin_lock_irqsave(&g_uart_imsc_lock);
    uintptr_t base = g_uart_base;
    if (g_uart_kind == UART_AUX) {
        uint32_t ier = mmio_read32(base, AUX_IER) & (AUX_IER_RX | AUX_IER_TX);
        ier |= ((set & UART_IRQ_RX) ? AUX_IER_RX : 0u) | ((set & UART_IRQ_TX) ? AUX_IER_TX : 0u);
        ier &= ~(((clear & UART_IRQ_RX) ? AUX_IER_RX : 0u) | ((clear & UART_IRQ_TX) ? AUX_IER_TX : 0u));
        mmio_write32(base, AUX_IER, ier ? ier | AUX_IER_NEEDED : 0u);
    } else {
        uint32_t imsc = mmio_read32(base, PL011_IMSC);
        imsc |= ((set & UART_IRQ_RX) ? PL011_IMSC_RXIM | PL011_IMSC_RTIM : 0u) | ((set & UART_IRQ_TX) ? PL011_IMSC_TXIM : 0u);
        imsc &= ~(((clear & UART_IRQ_RX) ? PL011_IMSC_RXIM | PL011_IMSC_RTIM : 0u) | ((clear & UART_IRQ_TX) ? PL011_IMSC_TXIM : 0u));
        mmio_write32(base, PL011_IMSC, imsc);
    }
    spin_unlock_irqrestore(&g_uart_imsc_lock, s);
}

// #75-audit F2 (test-only; production never sets this). Emulates the #67
// scenario the cons TX ring's room-wait + deadline exist to survive: a stalled
// host serial consumer whose TX FIFO never accepts another byte.
//
// Why not the uart_selftest_tx_bounded technique (swap g_uart_base at a scratch
// array whose FR reads TXFF forever): that test holds the swap IRQ-MASKED across
// one uart_putc. The room-wait must be held across a 20 ms SLEEP with IRQs open,
// during which the RX IRQ can touch a >0x3c offset the scratch array does not
// cover and every other CPU's console byte would land in it. A flag on the
// non-blocking primitive is narrower and sleep-safe: RX and the direct uart_putc
// path keep working (so kernel prints during the window still reach the wire)
// and only the ring's drain is starved.
//
// It MUST also suppress TXIM. A software-only stall creates a state the hardware
// cannot: the ring says "FIFO full" while the real FIFO is EMPTY, so an armed
// TXIM stays asserted against a drain that will never move a byte -- an IRQ
// storm. Stalling therefore forces TXIM off first, then gates the arm.
static bool g_uart_tx_test_stalled;   // relaxed-atomic: read in IRQ + process context

#ifdef KERNEL_TESTS
// The slow wire of uart_test_tx_sink. What it takes is written under the ring's lock.
static uint32_t g_uart_tx_sink;                   // bytes that it takes in a wait; 0: it is not there
static uint32_t g_uart_tx_sink_room;              // and still takes in this one
static void (*g_uart_tx_sink_behind)(void);
static uint8_t  g_uart_tx_sunk_last[UART_TEST_TX_SUNK];
static uint32_t g_uart_tx_sunk;                   // all that it has taken
static uint32_t g_uart_kept_aside;                // what uart_keep was given in all the stalls
#endif

// Whether a stalled line takes this byte all the same.
static bool uart_tx_stalled_takes(char c) {
#ifdef KERNEL_TESTS
    const uint32_t room = __atomic_load_n(&g_uart_tx_sink_room, __ATOMIC_RELAXED);
    if (!room) return false;
    __atomic_store_n(&g_uart_tx_sink_room, room - 1u, __ATOMIC_RELAXED);
    const uint32_t at = __atomic_fetch_add(&g_uart_tx_sunk, 1u, __ATOMIC_RELAXED);
    g_uart_tx_sunk_last[at % UART_TEST_TX_SUNK] = (uint8_t)c;
    return true;
#else
    (void)c;
    return false;
#endif
}

// Set as the receiver comes up, which only a console with a line has. The line of one that has
// none may be another device's as well, and nobody would serve ours.
static bool g_uart_has_line;

// #75 / P1-F. Arm or disarm the PL011 TX interrupt. Called by the cons TX ring
// (kernel/cons.c) under its ring lock, with the rule "TXIM armed iff the ring is
// non-empty" evaluated in the same critical section -- so a drain that empties
// the ring and a push that refills it can never leave a non-empty ring with TX
// interrupts off (the silent-console wedge).
void uart_tx_irq_set_enabled(bool en) {
    if (!uart_present() || !g_uart_has_line) return;
    if (__atomic_load_n(&g_uart_tx_test_stalled, __ATOMIC_RELAXED)) return;
    if (en) uart_imsc_update(UART_IRQ_TX, 0u);
    else    uart_imsc_update(0u, UART_IRQ_TX);
}

// #75: clear the TX raw-interrupt state. The TX drain clears
// FIRST, mirroring the RX clear-first discipline #172 established -- a source
// that is level-recomputed needs no clear, but one that is not would otherwise
// strand, and clearing first re-arms for anything arriving in the drain window.
void uart_tx_irq_clear(void) {
    if (!uart_present()) return;
    irq_clear(g_uart_base, UART_IRQ_TX);
}

// #75 / P1-F. NON-BLOCKING single-byte FIFO push: writes DR iff the TX FIFO has
// room, else returns false immediately. This is the primitive the ring drains
// through -- it NEVER spins, so it is safe to call under the ring lock and from
// IRQ context (unlike uart_putc, whose bounded TXFF spin is #67's compromise for
// the direct path).
bool uart_tx_try_putc(char c) {
    if (__atomic_load_n(&g_uart_tx_test_stalled, __ATOMIC_RELAXED)) return uart_tx_stalled_takes(c);
    const uintptr_t base = g_uart_base;
    return !base || tx_offer(base, c);
}

void uart_keep(const uint8_t *b, uint32_t n) {
#ifdef KERNEL_TESTS
    if (uart_test_tx_stalled()) {            // a test's own, which it takes out of the ring again
        __atomic_fetch_add(&g_uart_kept_aside, n, __ATOMIC_RELAXED);
        return;
    }
#endif
    keep((const char *)b, n);
}

#ifdef KERNEL_TESTS
// #75-audit F2 test hook -- see g_uart_tx_test_stalled. Stalling forces TXIM OFF
// before gating the arm, so the suppressed window can never leave the TX line
// asserted. Unstalling only clears the gate: it deliberately does NOT re-arm,
// because "TXIM armed iff the ring is non-empty" is the RING's invariant to
// re-establish (its next drain does so) -- re-arming here against an empty ring
// would be the very inversion the rule exists to prevent.
void uart_test_tx_stall(bool on) {
    if (on) {
        uart_tx_irq_set_enabled(false);   // still ungated: takes effect
        __atomic_store_n(&g_uart_tx_test_stalled, true, __ATOMIC_RELAXED);
    } else {
        __atomic_store_n(&g_uart_tx_test_stalled, false, __ATOMIC_RELAXED);
        g_uart_tx_sink = 0;
        g_uart_tx_sink_behind = 0;
        __atomic_store_n(&g_uart_tx_sink_room, 0u, __ATOMIC_RELAXED);
    }
}

// #130-R2 F2: so the harness can tell a leaked stall from a clean exit. A stall
// left on silences the console AND makes every later writer eat the #67 20 ms
// deadline per byte -- see cons_test_release_owned_state.
bool uart_test_tx_stalled(void) {
    return __atomic_load_n(&g_uart_tx_test_stalled, __ATOMIC_RELAXED);
}

void uart_test_tx_sink(uint32_t a_wait, void (*behind)(void)) {
    __atomic_store_n(&g_uart_tx_sunk, 0u, __ATOMIC_RELAXED);
    g_uart_tx_sink_behind = behind;
    g_uart_tx_sink = a_wait;
}

void uart_test_tx_takes(uint32_t n) {
    __atomic_store_n(&g_uart_tx_sink_room, n, __ATOMIC_RELAXED);
}

uint32_t uart_test_tx_sunk(uint8_t *out, uint32_t n) {
    const uint32_t all = __atomic_load_n(&g_uart_tx_sunk, __ATOMIC_RELAXED);
    if (n > UART_TEST_TX_SUNK) n = UART_TEST_TX_SUNK;
    if (n > all) n = all;
    for (uint32_t i = 0; i < n; i++) out[i] = g_uart_tx_sunk_last[(all - n + i) % UART_TEST_TX_SUNK];
    return n;
}

static uint32_t g_uart_tx_waits_out;   // the waits of uart_tx_drain_sync that a stall ended
uint32_t uart_test_tx_waits_out(void) {
    return __atomic_load_n(&g_uart_tx_waits_out, __ATOMIC_RELAXED);
}

uint32_t uart_test_kept_aside(void) {
    return __atomic_load_n(&g_uart_kept_aside, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

// True once the TX FIFO has fully drained to the wire.
bool uart_tx_fifo_empty(void) {
    if (!uart_present()) return true;
    if (g_uart_kind == UART_AUX) return tx_all_sent(g_uart_base);
    return (mmio_read32(g_uart_base, PL011_FR) & PL011_FR_TXFE) != 0u;
}

// #67: a stalled host serial consumer (a full host pty/pipe buffer, a paused
// terminal) leaves the TX FIFO full indefinitely. The original spin here was
// UNBOUNDED -- "fine at P1-B (single CPU, no scheduler)", but P1-F (IRQ-driven TX
// with a buffer) was never built, so this IS the live TX path. An unbounded spin
// goes interrupt-dead: the CPU cannot take its timer tick or an IPI while it
// waits -- a soundness hazard on the print path. The Halls crash dump runs
// IRQ-masked on a dying machine and MUST stay bounded (HX-I discipline), and #66
// proved a print spinning here inside an IRQ dispatch manufactures a seconds-long
// INTID stall (an interrupt-dead cpu0). Bound the wait: a wall-clock deadline
// once the timer is up, plus an unconditional iteration backstop -- timer_now_ns()
// returns 0 before timer_init (the deadline is inert during the earliest boot
// prints) and a frozen CNTVCT never advances, so the iteration cap covers both
// (the RNG-audit F1 / #101 F2 shape). On timeout DROP the byte: a stalled
// consumer is not reading it, and a bounded-but-lossy console is strictly sounder
// than a wedged CPU. Healthy case: TXFF is clear on entry, the loop body never
// runs, no timer is read (t0 is anchored lazily on the first spin), and this adds
// nothing to the common path.
//
// ONE wait, not one for each byte: a wire that let nothing go is given up, and what comes then
// is dropped at the first look, until the wire takes one. A boot has thousands of characters, and
// a UART whose clock or whose other side stands would hold it for minutes. The iteration cap
// is of all waits together for the same reason.
#define UART_TX_SPIN_MAX_NS    (20ull * 1000ull * 1000ull)   // 20 ms wall-clock
#define UART_TX_SPIN_MAX_ITERS (1u << 24)                    // ~16.7M FR-read backstop

static uint32_t g_uart_blind;   // looks at a wire that did not move, by a clock that did not either
static uint64_t g_uart_waited;  // what the boot CPU waited for the wire, in counts of timer_get_counter

uint64_t uart_waited(void) {
    return __atomic_load_n(&g_uart_waited, __ATOMIC_RELAXED);
}

struct uart_wait { uint64_t before, began; };   // what had been waited until then, and when; 0 for no wait

// An interrupt in here may wait and count as well: then both are read again.
static struct uart_wait wait_begins(void) {
    struct uart_wait w;
    do {
        w.before = uart_waited();
        w.began = timer_get_counter();
    } while (w.before != uart_waited());
    return w;
}

// Until there is room for a character, or, with `all`, until all of them are out. False when the
// wait ended first. `w` begins at the first look that found none, and is left alone where none did.
static bool look_at_wire(uintptr_t base, bool all, uint64_t longest, struct uart_wait *w) {
    bool waits = false;
    uint64_t from = 0;
    const uint32_t put = __atomic_load_n(&g_uart_put, __ATOMIC_RELAXED);
    while (!(all ? tx_all_sent(base) : tx_room(base))) {
        if (!all && __atomic_load_n(&g_uart_given_up, __ATOMIC_RELAXED)) return false;
        if (!waits) *w = wait_begins();                  // before the clock that the deadline goes by
        const uint64_t now = timer_now_ns();             // 0 before timer_init
        if (!waits) {
            waits = true;
            from = now;
        }
        if (now != from) {
            if (now - from < longest) continue;
            // Others may have had each place that came free, and then the wire is well.
            if (!all && put == __atomic_load_n(&g_uart_put, __ATOMIC_RELAXED)) __atomic_store_n(&g_uart_given_up, true, __ATOMIC_RELAXED);
            return false;
        }
        const uint32_t blind = __atomic_load_n(&g_uart_blind, __ATOMIC_RELAXED);
        if (blind >= UART_TX_SPIN_MAX_ITERS) return false;
        __atomic_store_n(&g_uart_blind, blind + 1u, __ATOMIC_RELAXED);
    }
    if (__atomic_load_n(&g_uart_blind, __ATOMIC_RELAXED)) __atomic_store_n(&g_uart_blind, 0u, __ATOMIC_RELAXED);
    return true;
}

// Stored and not added: a wait in an interrupt lies inside the one that it came into, and is not
// counted twice. So the sum is never more than the time that went by. It can be less: a wait in an
// interrupt that comes right between the clock and the store is lost. No exchange here, for this runs
// before the MMU is on as well.
static bool wait_for_wire(uintptr_t base, bool all, uint64_t longest) {
    struct uart_wait w = {0};
    const bool well = look_at_wire(base, all, longest, &w);
    if (w.began && smp_cpu_idx_self() == 0u)
        __atomic_store_n(&g_uart_waited, w.before + (timer_get_counter() - w.began), __ATOMIC_RELAXED);
    return well;
}

#define UART_TX_OFFERS 100u     // others that were quicker, each time there was room

static void wire_putc(char c) {
    const uintptr_t base = wire();
    if (!base) return;
    for (uint32_t i = 0; i < UART_TX_OFFERS && wait_for_wire(base, false, UART_TX_SPIN_MAX_NS); i++)
        if (tx_offer(base, c)) return;
}

static void uart_putc_wire(char c) {
    keep(&c, 1);
    wire_putc(c);
}

// Once a peer's extinction owns the console, this CPU's byte is dropped: the
// banner must reach the wire whole, and every gate matches it at column 0.
void uart_putc(char c) {
    int token = extinction_tx_enter();
    if (!token) return;
    uart_putc_wire(c);
    extinction_tx_exit(token);
}

#ifdef KERNEL_TESTS
// #67 regression (test-only; production callers never touch this). Proves
// uart_putc BOUNDS its TXFF spin: point the driver at a scratch region whose FR
// (offset PL011_FR) always reads TXFF-set, and whose LSR, an AUX UART's, has never
// room, IRQ-mask the swap window (so the boot
// CPU is the single console writer across it -- secondaries are idle in the test
// phase), call uart_putc, and confirm it RETURNS (an unbounded spin would hang
// the boot right here) and DROPPED the byte (the bound fired before the DR write,
// so the DR sentinel is untouched). Revert uart_putc's loop to `while(TXFF){}`
// and this hangs the boot -- the regression guard for the wiring, not just the
// bound arithmetic. Lives in uart.c for access to the static base + PL011 offsets
// (the #101 g_thread_switch_test_window_ns precedent: a test-only hook in a
// production file). uart_tx_drain_sync on the same region has to end and say false.
bool uart_selftest_tx_bounded(void) {
    // scratch[16] covers offsets 0x000..0x03c -- enough for uart_putc, which
    // touches only FR (0x18) + DR (0x00). Sizing is load-bearing on the IRQ mask
    // + UART-SPI-cpu0-affinity: no context runs a >0x3c UART access (e.g.
    // uart_rx_drain_locked's ICR at 0x44) on `scratch` while g_uart_base is
    // swapped -- cpu0 is masked here and the UART RX SPI routes only to cpu0
    // (gic.c GICv2/GICv3 SPI target = cpu0). Widen this array before adding any
    // >0x3c access reachable during the swap, or routing the UART SPI off cpu0.
    static volatile uint32_t scratch[16];
    scratch[PL011_FR / 4] = PL011_FR_TXFF;  // FR reads full forever
    scratch[PL011_DR / 4] = 0xdeadu;        // sentinel: a dropped byte won't overwrite it
    uintptr_t saved = g_uart_base;
    irq_state_t s = spin_lock_irqsave(NULL);
    const uint64_t waited = uart_waited();
    g_uart_base = (uintptr_t)scratch;
    uart_putc('x');                          // MUST terminate via the bound
    bool drained = uart_tx_drain_sync();     // likewise
    g_uart_base = saved;
    __atomic_store_n(&g_uart_waited, waited, __ATOMIC_RELAXED);     // the boot has not waited for a wire that is none
    spin_unlock_irqrestore(NULL, s);
    return scratch[PL011_DR / 4] == 0xdeadu && !drained; // the byte was dropped (DR untouched)
}

// The same standing wire, and what is counted of it (see uart.h). Interrupts are masked for the same reason.
struct uart_waits uart_selftest_waits(void) {
    static volatile uint32_t scratch[16];
    struct uart_waits w = {0};
    scratch[PL011_FR / 4] = PL011_FR_TXFF;
    scratch[AUX_LSR / 4] = 0u;
    const uintptr_t saved = g_uart_base;
    const irq_state_t s = spin_lock_irqsave(NULL);
    g_uart_base = (uintptr_t)scratch;
    const uint64_t before = uart_waited();
    uint64_t was = before;
    const uint64_t t = timer_get_counter();
    wire_putc('x');                          // waits UART_TX_SPIN_MAX_NS, and gives the wire up
    w.went_by = timer_get_counter() - t;
    w.standing = uart_waited() - was;
    was = uart_waited();
    wire_putc('x');                          // one look
    w.given_up = uart_waited() - was;
    was = uart_waited();
    scratch[PL011_FR / 4] = PL011_FR_TXFE;
    scratch[AUX_LSR / 4] = AUX_LSR_ROOM;
    wire_putc('x');
    w.with_room = uart_waited() - was;
    g_uart_base = saved;
    __atomic_store_n(&g_uart_waited, before, __ATOMIC_RELAXED);     // as above
    spin_unlock_irqrestore(NULL, s);
    w.at_least = UART_TX_SPIN_MAX_NS;
    return w;
}
#endif // KERNEL_TESTS

static void uart_tx_init(void);
static u32 uart_rx_drain_locked(void);

// A-4c-1: the receiver. Switched on first (a pure OR: what is on stays), then its interrupts,
// and then the FIFO is emptied once. A byte can be there already: QEMU's PL011 takes them
// whether it is on or not, firmware leaves a real one on. The receive interrupt is raised as
// the FIFO REACHES its level (QEMU: one byte, pl011_receive), so what lies in it from before
// would keep it from ever being raised again, and the handler is the FIFO's only reader: one
// key pressed during the boot, and the console heard nothing any more, no break either.
uint32_t uart_rx_init(void) {
    uintptr_t base = g_uart_base;
    if (!base) return 0;
    g_uart_has_line = true;
    switch_on(base, UART_IRQ_RX);
    uart_imsc_update(UART_IRQ_RX, 0u);
    uart_tx_init();   // #75 / P1-F: same bring-up covers the TX direction
    irq_state_t s = spin_lock_irqsave(&g_uart_rx_lock);
    const u32 early = uart_rx_drain_locked();
    spin_unlock_irqrestore(&g_uart_rx_lock, s);
    return early;
}

#ifdef KERNEL_TESTS
// Regression guard (#943): the RX path is live iff the UART is master-enabled
// (CR.UARTEN) AND receive-enabled (CR.RXE). QEMU's PL011 resets with UARTEN
// clear; before uart_rx_init set it, the console silently never received.
bool uart_rx_path_enabled(void) {
    if (!uart_present()) return false;
    if (g_uart_kind == UART_AUX) return (mmio_read32(g_uart_base, AUX_CNTL) & AUX_CNTL_RX) != 0u;
    uint32_t cr = mmio_read32(g_uart_base, PL011_CR);
    return (cr & PL011_CR_UARTEN) != 0u && (cr & PL011_CR_RXE) != 0u;
}
#endif // KERNEL_TESTS

// Max bytes drained per RX IRQ. BOUNDED to break the freeze (#172): an
// unbounded `while (!RXFE)` drain livelocked the CPU under sustained input.
// QEMU's chardev refills the PL011 RX FIFO as fast as the guest drains it --
// especially under HVF, where QEMU's main loop runs on a PARALLEL host thread
// and tops the FIFO up concurrently with the guest's drain, so RXFE never
// became true and the handler never returned (IRQs masked -> no timer tick, no
// preempt -> whole-OS freeze; reproduced holding an arrow key in nora AND in
// the cooked ut shell, both accels -- TCG needs faster input since its vCPU +
// main loop are serialized). 64 = 4 PL011 FIFO depths: a normal burst drains in
// one IRQ.
//
// An iteration is two MMIO (FR + DR) and one cons_rx_receive under g_cons.lock;
// nothing in the loop masks or unmasks. If it grows an MMIO-bearing arm,
// re-derive the cost rather than inheriting this comment.
#define UART_RX_DRAIN_MAX  64u

// The RX FIFO drain. Caller holds g_uart_rx_lock. Clears the RX and
// RX-timeout interrupts FIRST, then hands every byte in the FIFO to the console.
//
// Clear-FIRST is the #172 fix: the QEMU PL011 RX interrupt is RECEIVE-driven and
// NOT recomputed from the FIFO level on an ICR clear (confirmed via gdb: FIFO
// FULL yet RXRIS clear), so clearing AFTER the drain would strand a byte
// arriving in the post-drain window and wedge the FIFO. Clearing first re-arms
// for any drain-window arrival; the drain reads every byte already latched.
// UART_RX_DRAIN_MAX is the separate livelock bound; a budget hit leaves the
// rest to the re-fire, as #172 has it.
static u32 uart_rx_drain_locked(void) {
    uintptr_t base = g_uart_base;
    u32 taken = 0;
    irq_clear(base, UART_IRQ_RX);            // #172 clear-first
    for (; taken < UART_RX_DRAIN_MAX; taken++) {
        uint8_t byte;
        bool is_break;
        if (!rx_take(base, &byte, &is_break)) break;
        cons_rx_receive(byte, is_break);
    }
    return taken;
}

// A-4c-1: PL011 RX IRQ handler (GIC dispatch target; IRQ context, IRQs masked at
// PSTATE). Drains the FIFO under g_uart_rx_lock into the console, which never
// refuses a byte (vote 73). After the handler
// returns + the GIC EOIs, the exception-return window lets the lower-INTID timer
// (27 < the UART SPI 33, equal GIC priority -> the timer wins the tie) interleave
// so the scheduler runs.
// #75 / P1-F: the PL011 SPI is ONE line shared by RX, RX-timeout and TX, so the
// handler dispatches on MIS (masked interrupt status) and services whichever
// sources are pending. TX is serviced FIRST: it is the cheap, non-blocking arm
// (pop ring -> FIFO while there is room) and draining it promptly is what keeps
// a blocked writer's room-wait short. RX keeps its own lock.
//
// TXIC is cleared by the drain in cons.c under the ring lock (the ring's state
// and the interrupt's state must be decided together -- see uart_tx_irq_set_enabled).
void uart_irq_handler(uint32_t intid, void *arg) {
    (void)intid;
    (void)arg;

    const uint32_t pending = irq_pending(g_uart_base);

    if (pending & UART_IRQ_TX) cons_tx_drain_from_irq();

    if (pending & UART_IRQ_RX) {
        irq_state_t s = spin_lock_irqsave(&g_uart_rx_lock);
        (void)uart_rx_drain_locked();
        spin_unlock_irqrestore(&g_uart_rx_lock, s);
    }
}

// #75 / P1-F: enable the transmitter + clear any stale TX raw-interrupt state.
// TXIM itself stays MASKED here -- the ring arms it only when it actually has
// bytes the FIFO could not take (uart_tx_irq_set_enabled). Called from
// uart_rx_init so the one boot-time UART bring-up covers both directions.
static void uart_tx_init(void) {
    uintptr_t base = g_uart_base;
    switch_on(base, UART_IRQ_TX);
    irq_clear(base, UART_IRQ_TX);
}

// #75: drain the TX FIFO to the wire, bounded. The extinction / Halls path
// calls this BEFORE its own direct-DR dump so pre-crash ring output is not lost,
// and it must stay bounded for the same reason uart_putc is (HX-I: a dying
// machine runs IRQ-masked and must never spin unboundedly).
#define UART_TX_DRAIN_MAX_NS (50ull * 1000ull * 1000ull)   // 32 characters at 9600 baud take 34 ms

bool uart_tx_drain_sync(void) {
#ifdef KERNEL_TESTS
    if (uart_test_tx_stalled()) {
        __atomic_fetch_add(&g_uart_tx_waits_out, 1u, __ATOMIC_RELAXED);
        // Not on a dying machine: it holds the ring's lock for good.
        if ((g_uart_tx_sink || g_uart_tx_sink_behind) && !cons_tx_claimed_for_dump()) {
            __atomic_store_n(&g_uart_tx_sink_room, g_uart_tx_sink, __ATOMIC_RELAXED);
            cons_tx_drain_from_irq();        // as the interrupt does while the FIFO empties
            __atomic_store_n(&g_uart_tx_sink_room, 0u, __ATOMIC_RELAXED);
            if (g_uart_tx_sink_behind) g_uart_tx_sink_behind();
        }
        return false;
    }
#endif
    const uintptr_t base = wire();
    return !base || wait_for_wire(base, true, UART_TX_DRAIN_MAX_NS);
}

void uart_puts(const char *s) {
    while (*s) {
        // Translate '\n' to '\r\n' so output looks correct on a real
        // terminal (and on QEMU's `-serial mon:stdio` host-side tty,
        // which doesn't itself do CR translation).
        if (*s == '\n') {
            uart_putc('\r');
        }
        uart_putc(*s);
        s++;
    }
}

void uart_puthex64(uint64_t v) {
    static const char hexdigits[] = "0123456789abcdef";
    uart_putc('0');
    uart_putc('x');
    for (int i = 60; i >= 0; i -= 4) {
        uart_putc(hexdigits[(v >> i) & 0xF]);
    }
}

void uart_putdec(uint64_t v) {
    // Max uint64 is 20 decimal digits.
    char buf[21];
    int i = 0;
    if (v == 0) {
        uart_putc('0');
        return;
    }
    while (v) {
        buf[i++] = '0' + (v % 10);
        v /= 10;
    }
    // Buffer is in reverse order; emit highest-order digit first.
    while (i > 0) {
        uart_putc(buf[--i]);
    }
}
