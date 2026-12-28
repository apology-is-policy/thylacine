#!/usr/bin/env python3
"""The driver of the kernel's console does what each of its two UARTs needs.

QEMU's PL011 and its AUX UART forgive what a board does not: that one sends with its FIFO
full, asks one that is switched off, or writes a character while the speed's registers are
open. This drives arch/arm64/uart.c against two that are made up in
tools/host-tests/uart.c, off, held, stuck, dead, endless, and with a clock that stands still.

Needs clang ($CC, or $LLVM_PREFIX's). --mutants plants faults in a copy of the driver;
each must be seen.
"""
from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SRC = hostc.ROOT / "arch/arm64/uart.c"
PROGRAM = hostc.ROOT / "tools/host-tests/uart.c"
ENV = hostc.ROOT / "tools/host-tests/uart-env"
FAULTS = {
    "power_not_asked": ("        if (!(mmio_read32((uintptr_t)power, 0) & AUX_POWER_UART)) return false;\n", ""),
    "power_of_another": ("#define AUX_POWER_UART    (1u << 0)", "#define AUX_POWER_UART    (1u << 1)"),
    "sender_not_asked": ("        if (!(mmio_read32((uintptr_t)pa, AUX_CNTL) & AUX_CNTL_TX)) return false;\n", ""),
    "receiver_asked": ("mmio_read32((uintptr_t)pa, AUX_CNTL) & AUX_CNTL_TX", "mmio_read32((uintptr_t)pa, AUX_CNTL) & AUX_CNTL_RX"),
    "speed_left_open": ("if (lcr & AUX_LCR_SPEED) mmio_write32", "if (0) mmio_write32"),
    "format_lost": ("AUX_LCR, lcr & ~AUX_LCR_SPEED", "AUX_LCR, 0u"),
    "speed_closed_late": ("        if (lcr & AUX_LCR_SPEED) mmio_write32((uintptr_t)pa, AUX_LCR, lcr & ~AUX_LCR_SPEED);\n", "        (void)lcr;\n",
                          "wire_putc(g_kept.text[i % UART_KEPT]);\n    return true;",
                          "wire_putc(g_kept.text[i % UART_KEPT]);\n    if (kind == UART_AUX) mmio_write32(g_uart_pa, AUX_LCR, 3u);\n    return true;"),
    "kept_not_sent": ("i < end; i++) wire_putc", "i < end && 0; i++) wire_putc"),
    "kept_from_the_start": ("end > UART_KEPT ? end - UART_KEPT : 0", "0"),
    "aux_like_a_pl011": ("    g_uart_kind = kind;\n", "    g_uart_kind = UART_PL011;\n"),
    "span_of_the_other": ("g_uart_kind == UART_AUX ? UART_AUX_SPAN : UART_PL011_SPAN", "UART_AUX_SPAN - 4u"),
    "place_in_the_page_lost": ("in_page + span) + in_page;", "in_page + span);"),
    "span_without_the_place": ("(paddr_t)(g_uart_pa - in_page), in_page + span)", "(paddr_t)(g_uart_pa - in_page), span)"),
    "physical_for_good": ("return extinction_mmu_off() ? g_uart_pa : g_uart_base;", "return g_uart_pa;"),
    "aux_room_is_all_sent": ("(mmio_read32(base, AUX_LSR) & AUX_LSR_ROOM) != 0u;", "(mmio_read32(base, AUX_LSR) & AUX_LSR_SENT) != 0u;"),
    "aux_room_not_asked": ("if (g_uart_kind == UART_AUX) return (mmio_read32(base, AUX_LSR) & AUX_LSR_ROOM) != 0u;", "if (g_uart_kind == UART_AUX) return true;"),
    "pl011_room_not_asked": ("return (mmio_read32(base, PL011_FR) & PL011_FR_TXFF) == 0u;", "return true;"),
    "sign_kept": ("(uint32_t)(unsigned char)c", "(uint32_t)(signed char)c"),
    "aux_sent_is_room": ("(mmio_read32(base, AUX_LSR) & AUX_LSR_SENT) != 0u", "(mmio_read32(base, AUX_LSR) & AUX_LSR_ROOM) != 0u"),
    "pl011_last_one_forgotten": ("(PL011_FR_TXFE | PL011_FR_BUSY)) == PL011_FR_TXFE", "PL011_FR_TXFE) == PL011_FR_TXFE"),
    "aux_reads_nothing": ("if (!(mmio_read32(base, AUX_LSR) & AUX_LSR_BYTE)) return false;", ""),
    "pl011_reads_nothing": ("if (mmio_read32(base, PL011_FR) & PL011_FR_RXFE) return false;", ""),
    "break_from_a_nul": ("        *is_break = false;\n", "        *is_break = *byte == 0;\n"),
    "break_not_told": ("*is_break = (dr & PL011_DR_BE) != 0u;", "*is_break = false;"),
    "aux_hears_breaks": ("return uart_present() && g_uart_kind == UART_PL011;", "return uart_present();"),
    "aux_received_unasked": ("if ((on & AUX_IER_RX) && (lsr & AUX_LSR_BYTE))", "if (lsr & AUX_LSR_BYTE)"),
    "aux_sends_unasked": ("if ((on & AUX_IER_TX) && (lsr & AUX_LSR_ROOM))", "if (lsr & AUX_LSR_ROOM)"),
    "aux_halves_exchanged": ("#define AUX_IER_RX        (1u << 0)", "#define AUX_IER_RX        (1u << 1)",
                             "#define AUX_IER_TX        (1u << 1)", "#define AUX_IER_TX        (1u << 0)"),
    "aux_needed_bits": ("ier ? ier | AUX_IER_NEEDED : 0u", "ier"),
    "raw_for_masked": ("#define PL011_MIS         0x040", "#define PL011_MIS         0x03c"),
    "only_the_timeout": ("mis & (PL011_IMSC_RXIM | PL011_IMSC_RTIM)", "mis & PL011_IMSC_RTIM"),
    "aux_clears": ("static void irq_clear(uintptr_t base, uint32_t set) {\n    if (g_uart_kind == UART_AUX) return;\n",
                   "static void irq_clear(uintptr_t base, uint32_t set) {\n"),
    "cleared_behind": ("    irq_clear(base, UART_IRQ_RX);            // #172 clear-first\n", "",
                       "if (!rx_take(base, &byte, &is_break)) return;", "if (!rx_take(base, &byte, &is_break)) { irq_clear(base, UART_IRQ_RX); return; }"),
    "never_cleared": ("    irq_clear(base, UART_IRQ_RX);            // #172 clear-first\n", ""),
    "old_ones_left": ("    switch_on(base, UART_IRQ_RX);\n    irq_clear(base, UART_IRQ_RX);\n", "    switch_on(base, UART_IRQ_RX);\n"),
    "receiver_left_off": ("    switch_on(base, UART_IRQ_RX);\n", ""),
    "aux_switches_lost": ("mmio_write32(base, AUX_CNTL, mmio_read32(base, AUX_CNTL) | (", "mmio_write32(base, AUX_CNTL, ("),
    "pl011_switches_lost": ("mmio_write32(base, PL011_CR, mmio_read32(base, PL011_CR) | ", "mmio_write32(base, PL011_CR, "),
    "aux_receiver_masked": ("uint32_t ier = mmio_read32(base, AUX_IER) & (AUX_IER_RX | AUX_IER_TX);", "uint32_t ier = 0;"),
    "pl011_receiver_masked": ("uint32_t imsc = mmio_read32(base, PL011_IMSC);", "uint32_t imsc = 0;"),
    "aux_sender_stays_on": ("((clear & UART_IRQ_TX) ? AUX_IER_TX : 0u)", "0u"),
    "pl011_sender_stays_on": ("((clear & UART_IRQ_TX) ? PL011_IMSC_TXIM : 0u)", "0u"),
    "interrupts_without_a_lock": ("irq_state_t s = spin_lock_irqsave(&g_uart_imsc_lock);", "",
                                  "    spin_unlock_irqrestore(&g_uart_imsc_lock, s);\n", ""),
    "one_lock_for_both": ("    irq_state_t s = spin_lock_irqsave(&g_uart_imsc_lock);", "    irq_state_t s = spin_lock_irqsave(&g_uart_rx_lock);",
                          "spin_unlock_irqrestore(&g_uart_imsc_lock, s);", "spin_unlock_irqrestore(&g_uart_rx_lock, s);",
                          "        irq_state_t s = spin_lock_irqsave(&g_uart_rx_lock);\n        uart_rx_drain_locked();",
                          "        irq_state_t s = spin_lock_irqsave(&g_uart_rx_lock);\n        uart_imsc_update(UART_IRQ_RX, 0u);\n        uart_rx_drain_locked();"),
    "no_end_to_a_turn": ("budget != 0u; budget--)", "budget != 0u;)"),
    "no_deadline": ("            if (now - from >= longest) return false;\n", ""),
    "no_round_limit": ("        if (blind >= UART_TX_SPIN_MAX_ITERS) return false;\n", ""),
    "a_whole_wait_each": ("    bool waits = false;\n    uint64_t from = 0;\n", "    bool waits = false;\n    uint64_t from = 0;\n    g_uart_blind = 0;\n"),
    "blind_for_good": ("    if (__atomic_load_n(&g_uart_blind, __ATOMIC_RELAXED)) __atomic_store_n", "    if (0) __atomic_store_n"),
    "sighted_after_a_wait_alone": ("    if (__atomic_load_n(&g_uart_blind, __ATOMIC_RELAXED)) __atomic_store_n", "    if (waits) __atomic_store_n"),
    "sent_all_the_same": ("if (base && wait_for_wire(base, false, UART_TX_SPIN_MAX_NS)) tx_put(base, c);",
                          "if (base) { (void)wait_for_wire(base, false, UART_TX_SPIN_MAX_NS); tx_put(base, c); }"),
    "waits_for_the_other": ("while (!(all ? tx_all_sent(base) : tx_room(base)))", "while (!(all ? tx_room(base) : tx_all_sent(base)))"),
    "drain_as_short": ("wait_for_wire(base, true, UART_TX_DRAIN_MAX_NS)", "wait_for_wire(base, true, UART_TX_SPIN_MAX_NS)"),
    "drain_says_yes": ("return !base || wait_for_wire(base, true, UART_TX_DRAIN_MAX_NS);", "if (base) (void)wait_for_wire(base, true, UART_TX_DRAIN_MAX_NS);\n    return true;"),
    "try_waits": ("        if (!tx_room(base)) return false;\n", "        while (!tx_room(base)) if (extinction_mmu_off()) return false;\n"),
    "refused_and_kept": ("        if (!tx_room(base)) return false;\n", "        if (!tx_room(base)) { keep(c); return false; }\n"),
    "sent_and_not_kept": ("        tx_put(base, c);\n    }\n    keep(c);\n    return true;", "        tx_put(base, c);\n        return true;\n    }\n    keep(c);\n    return true;"),
    "printed_and_not_kept": ("    keep(c);\n    wire_putc(c);", "    if (!wire()) keep(c);\n    wire_putc(c);"),
    "left_off": ("if ((cr & on) != on) mmio_write32((uintptr_t)pa, PL011_CR, cr | on);", "(void)cr, (void)on;"),
    "switched_on_anyway": ("if ((cr & on) != on) mmio_write32", "mmio_write32"),
    "on_and_nothing_else": ("PL011_CR, cr | on);", "PL011_CR, on);"),
    "a_dying_cpu_is_talked_over": ("    if (!token) return;\n", ""),
}


def main() -> int:
    logs, mutants = hostc.arguments(__doc__)
    check = lambda exe, work, say: hostc.verdicts(exe, work, say, 60)  # noqa: E731
    if check(hostc.build(PROGRAM, SRC, logs / "uart", *hostc.SANE, env=ENV), logs / "true", print):
        print("FAIL")
        return 1
    if mutants and hostc.unseen(PROGRAM, SRC, FAULTS, logs, check, env=ENV):
        print("FAIL")
        return 1
    print("PASS" + (f": {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
