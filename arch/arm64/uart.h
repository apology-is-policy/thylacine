// The kernel's console: a PL011 or the BCM2835's AUX UART, polled for output and driven by
// its interrupt once there is one. Which one it is, and whether there is one, the device tree says
// (console_tree.h). What is printed is kept in memory as well: until that is known, on a board
// whose console we cannot drive, and for a wire that takes all of it and leads nowhere.

#ifndef THYLACINE_ARCH_ARM64_UART_H
#define THYLACINE_ARCH_ARM64_UART_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <thylacine/logscreen.h>
#include <thylacine/types.h>

enum uart_kind { UART_PL011, UART_AUX };

// How much of its registers the driver touches: up to and with the one that clears
// interrupts, or, of an AUX UART, the one that has its speed. A console with fewer is not used.
#define UART_PL011_SPAN 0x48u
#define UART_AUX_SPAN   0x2cu

// The console whose first register is at `pa`. Before the MMU is on; what was printed until
// then goes out first. `power` is, for an AUX UART, the word whose lowest bit says that it is
// on. False, and nothing of it touched but that word, if firmware left it off.
bool uart_use(enum uart_kind kind, paddr_t pa, paddr_t power);

// Give it its address in the vmalloc range, which holds from the moment the MMU is on.
// The last thing before that: nothing may be printed in between. Nothing without a console.
void uart_map(void);

// Whether a break on the line reaches us. An AUX UART cannot tell one from a NUL.
bool uart_hears_breaks(void);

// Whether there is a console, and that address, for the banner. 0 without one.
bool uart_present(void);
uintptr_t uart_get_base(void);

// What firmware had set before the first write of ours. Nobody promises any of it: on a wire
// that says nonsense this tells how it was set up. The divisor and its 64ths are a PL011's; an
// AUX UART has a number that stands for its speed, and no parts.
struct uart_found { enum uart_kind kind; uint32_t control, line, divisor, parts; };
const struct uart_found *uart_found(void);

// What was printed, the last UART_KEPT bytes of it, whether the wire took them or not. For a
// debugger, and for whoever reads the memory of a board that says nothing.
#define UART_KEPT (16u << 10)
struct uart_kept {
    char mark[8];               // "THYLOG 1"
    uint32_t size, zero;        // of text
    uint64_t written;           // in all; the next byte goes to written % size
    char text[UART_KEPT];
};
const struct uart_kept *uart_kept(void);
uint64_t uart_written(void);                // its `written`, on any CPU

// The ring of logscreen.h with the last LOGRING_PLACES of them, for a reader that goes along. What
// was printed before the first call is copied into it, and from then on each byte goes into both:
// that call comes with the MMU on and while one CPU runs.
_Static_assert(LOGRING_PLACES <= UART_KEPT, "the record has them");
const u32 *uart_mirror(void);

// Keep these as well. The ring of cons.c does as they go into it, in the order in which they
// were printed: what a wire that stands never takes is in the record all the same.
void uart_keep(const uint8_t *b, uint32_t n);

void uart_putc(char c);
void uart_puts(const char *s);

// How long the boot CPU has waited for the serial wire, in counts of timer_get_counter: a real line
// of 115200 baud takes 87 us for a character, and the FIFO holds 16. Counted before timer_init as well.
uint64_t uart_waited(void);

#ifdef KERNEL_TESTS
// #67 regression helper (test-only). Proves uart_putc BOUNDS its TXFF spin --
// it points the driver at a scratch region whose FR reads TX-full forever, IRQ-
// masks the swap, calls uart_putc, and returns true iff it terminated AND dropped
// the byte (a bounded, lossy TX beats an interrupt-dead CPU when the host serial
// consumer stalls). An unbounded spin would hang the boot inside this call.
bool uart_selftest_tx_bounded(void);

// What uart_waited says of such a wire: `standing` for the character that is waited for, whole, beside what
// `went_by` in it and the ns that it takes `at_least`; `given_up` for the next one, which gets one look; and
// `with_room` for one that the wire takes. Only on the boot CPU.
struct uart_waits { uint64_t standing, went_by, at_least, given_up, with_room; };
struct uart_waits uart_selftest_waits(void);
#endif // KERNEL_TESTS

// A-4c-1: kernel UART console RX.
//
// Unmask the RX interrupts (a PL011's IMSC.RXIM | RTIM) and take in what had come before;
// how many characters those were. boot_main() calls this once, for a console whose line the
// device tree names, and attaches uart_irq_handler to it.
uint32_t uart_rx_init(void);

#ifdef KERNEL_TESTS
// True iff the RX path is live (a PL011's CR.UARTEN + CR.RXE both set). QEMU's
// PL011 resets UARTEN clear, so this is false until uart_rx_init() runs --
// the #943 regression guard for "the console silently never receives".
bool uart_rx_path_enabled(void);
#endif // KERNEL_TESTS

// IRQ handler (GIC dispatch target; runs in IRQ context). The UART's SPI
// is ONE line shared by RX, RX-timeout and TX, so this dispatches on what is pending.
// RX: drains the RX FIFO, splitting each 12-bit DR entry into a data byte + a
// break flag, and hands each to cons_rx_receive; clears the RX interrupts first.
// TX (#75 / P1-F): calls cons_tx_drain_from_irq to pop the cons TX ring into
// the FIFO. TX is serviced first -- it is the cheap non-blocking arm, and
// draining promptly is what keeps a blocked writer's room-wait short.
void uart_irq_handler(uint32_t intid, void *arg);

// #75 / P1-F. NON-BLOCKING single-byte FIFO push: writes DR iff the TX FIFO has
// room, else returns false at once. NEVER spins, so unlike uart_putc it is safe
// under a spinlock and in IRQ context -- this is the primitive the cons TX ring
// drains through.
bool uart_tx_try_putc(char c);

// True once the TX FIFO has fully drained to the wire (FR.TXFE; an AUX UART says it when
// the last character is out as well).
bool uart_tx_fifo_empty(void);

// #75 / P1-F. Arm or disarm the TX interrupt (a PL011's IMSC.TXIM). The cons TX
// ring calls this under its ring lock so "TXIM armed iff the ring is non-empty"
// is decided in one critical section -- a non-empty ring left with TX interrupts
// off is a silently wedged console. Every IMSC read-modify-write (RX and TX
// alike) is serialized by an internal leaf lock, because the two directions are
// driven under DIFFERENT outer locks and would otherwise lose updates.
void uart_tx_irq_set_enabled(bool en);

// #75 / P1-F. Clear the TX raw-interrupt state (ICR is write-1-to-clear, so no
// IMSC serialization is needed). The ring's drain clears FIRST, mirroring the
// RX clear-first discipline #172 established.
void uart_tx_irq_clear(void);

#ifdef KERNEL_TESTS
// #75-audit F2 (TEST-ONLY -- no production caller). Emulate a stalled host
// serial consumer: uart_tx_try_putc returns false and TXIM arming is gated, so
// the cons TX ring can never drain. This is how the room-wait park and the #67
// deadline drop are reached deterministically; both are otherwise only
// incidentally covered. RX and the direct uart_putc path are UNAFFECTED, so the
// console keeps working for kernel prints across the stalled window.
void uart_test_tx_stall(bool on);
bool uart_test_tx_stalled(void);
uint32_t uart_test_tx_waits_out(void);   // uart_tx_drain_sync's false answers under a stall
uint32_t uart_test_kept_aside(void);     // bytes that uart_keep only counted, for they came under one
// Under a stall: a wire that is read, but slowly. In each wait of uart_tx_drain_sync, which
// runs out, `a_wait` bytes leave the ring, and `behind` (or NULL) may write more, or call this
// again for a wire that changes. None of them reaches the real wire: uart_test_tx_sunk gives
// the last of them. The stall's end ends it.
#define UART_TEST_TX_SUNK 64u
void uart_test_tx_sink(uint32_t a_wait, void (*behind)(void));
uint32_t uart_test_tx_sunk(uint8_t *out, uint32_t n);
// Under a stall: the wire takes the next `n` bytes as they are offered, and no interrupt asks for more.
void uart_test_tx_takes(uint32_t n);
#endif // KERNEL_TESTS

// #75. Bounded wait for the TX FIFO and the shift register to drain to the wire. The extinction /
// Halls path calls this before its own direct-DR dump so pre-crash ring output
// is not lost; bounded for the same reason uart_putc is (HX-I -- a dying machine
// runs IRQ-masked and must never spin unboundedly). False when the bound ended the
// wait: nobody reads the other end, and a caller in a loop has to stop there.
bool uart_tx_drain_sync(void);


// Print an unsigned 64-bit integer in hexadecimal, prefixed with "0x" and
// zero-padded to 16 hex digits (i.e. "0x0000000040080000"). Used for the
// boot banner's address fields.
void uart_puthex64(uint64_t v);

// Print an unsigned decimal. No padding, no negative values.
void uart_putdec(uint64_t v);

#endif // THYLACINE_ARCH_ARM64_UART_H
