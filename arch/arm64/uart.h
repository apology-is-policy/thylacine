// The kernel's console: a PL011, polled for output and driven by its interrupt once there
// is one. Which one it is, and whether there is one, the device tree says
// (console_tree.h); until that is known, and on a board whose console we cannot drive,
// what is printed is kept in memory.

#ifndef THYLACINE_ARCH_ARM64_UART_H
#define THYLACINE_ARCH_ARM64_UART_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <thylacine/types.h>

// How much of its registers the driver touches: up to and with the one that clears
// interrupts. A console with fewer is not used.
#define UART_PL011_SPAN 0x48u

// The PL011 whose first register is at `pa`. Before the MMU is on; what was printed until
// then goes out first.
void uart_use(paddr_t pa);

// Give it its address in the vmalloc range, which holds from the moment the MMU is on.
// The last thing before that: nothing may be printed in between. Nothing without a console.
void uart_map(void);

// Whether there is a console, and that address, for the banner. 0 without one.
bool uart_present(void);
uintptr_t uart_get_base(void);

// Without a console: what was printed, the last UART_KEPT bytes of it. For a debugger, and
// for whoever reads the memory of a board that says nothing.
#define UART_KEPT (16u << 10)
struct uart_kept {
    char mark[8];               // "THYLOG 1"
    uint32_t size, zero;        // of text
    uint64_t written;           // in all; the next byte goes to written % size
    char text[UART_KEPT];
};
const struct uart_kept *uart_kept(void);

void uart_putc(char c);
void uart_puts(const char *s);

#ifdef KERNEL_TESTS
// #67 regression helper (test-only). Proves uart_putc BOUNDS its TXFF spin --
// it points the driver at a scratch region whose FR reads TX-full forever, IRQ-
// masks the swap, calls uart_putc, and returns true iff it terminated AND dropped
// the byte (a bounded, lossy TX beats an interrupt-dead CPU when the host serial
// consumer stalls). An unbounded spin would hang the boot inside this call.
bool uart_selftest_tx_bounded(void);
#endif // KERNEL_TESTS

// A-4c-1: kernel UART console RX.
//
// PL011 interrupt number. On the QEMU virt machine the PL011 is wired to
// GIC SPI 1 = INTID 33. Hardcoded as the platform fallback (the same shape
// as the base-address fallback above): DTB `interrupts`-property parsing
// does not exist at v1.0 and is a Lazarus/portability follow-up. v1.0
// targets QEMU virt, so this is complete, not a half-version.
#define UART_INTID_PL011  33u

// Unmask the PL011 RX + RX-timeout interrupts (IMSC.RXIM | RTIM) after
// clearing any stale RX raw-interrupt state. boot_main() calls this once,
// then gic_attach(UART_INTID_PL011, uart_rx_handler, ...) + gic_enable_irq.
void uart_rx_init(void);

#ifdef KERNEL_TESTS
// True iff the PL011 RX path is live (CR.UARTEN + CR.RXE both set). QEMU's
// PL011 resets UARTEN clear, so this is false until uart_rx_init() runs --
// the #943 regression guard for "the console silently never receives".
bool uart_rx_path_enabled(void);
#endif // KERNEL_TESTS

// PL011 IRQ handler (GIC dispatch target; runs in IRQ context). The PL011 SPI
// is ONE line shared by RX, RX-timeout and TX, so this dispatches on MIS.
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

// True once the TX FIFO has fully drained to the wire (FR.TXFE).
bool uart_tx_fifo_empty(void);

// #75 / P1-F. Arm or disarm the PL011 TX interrupt (IMSC.TXIM). The cons TX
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
// Under a stall: a wire that is read, but slowly. In each wait of uart_tx_drain_sync, which
// runs out, `a_wait` bytes leave the ring, and `behind` (or NULL) may write more, or call this
// again for a wire that changes. None of them reaches the real wire: uart_test_tx_sunk gives
// the last of them. The stall's end ends it.
#define UART_TEST_TX_SUNK 64u
void uart_test_tx_sink(uint32_t a_wait, void (*behind)(void));
uint32_t uart_test_tx_sunk(uint8_t *out, uint32_t n);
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
