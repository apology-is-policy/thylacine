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
    "aux_found_as_we_left_it": (".line = lcr,", ".line = lcr & ~AUX_LCR_SPEED,"),
    "pl011_found_as_we_left_it": (".control = cr,", ".control = cr | on,"),
    "aux_speed_of_another": ("mmio_read32((uintptr_t)pa, AUX_BAUD)", "mmio_read32((uintptr_t)pa, AUX_CNTL)"),
    "pl011_parts_lost": (", .parts = mmio_read32((uintptr_t)pa, PL011_FBRD)", ""),
    "pl011_form_lost": (".line = mmio_read32((uintptr_t)pa, PL011_LCR_H)", ".line = 0"),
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
                       "if (!rx_take(base, &byte, &is_break)) break;", "if (!rx_take(base, &byte, &is_break)) { irq_clear(base, UART_IRQ_RX); break; }"),
    "never_cleared": ("    irq_clear(base, UART_IRQ_RX);            // #172 clear-first\n", ""),
    "deaf_after_an_early_key": ("const u32 early = uart_rx_drain_locked();", "const u32 early = 0;"),
    "early_key_cleared_alone": ("const u32 early = uart_rx_drain_locked();", "const u32 early = 0;\n    irq_clear(base, UART_IRQ_RX);"),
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
                          "        irq_state_t s = spin_lock_irqsave(&g_uart_rx_lock);\n        (void)uart_rx_drain_locked();",
                          "        irq_state_t s = spin_lock_irqsave(&g_uart_rx_lock);\n        uart_imsc_update(UART_IRQ_RX, 0u);\n        (void)uart_rx_drain_locked();"),
    "no_end_to_a_turn": ("; taken < UART_RX_DRAIN_MAX; taken++)", "; ; taken++)"),
    "no_deadline": ("            if (now - from < longest) continue;\n", "            continue;\n"),
    "a_wait_for_each": ("        if (!all && __atomic_load_n(&g_uart_given_up, __ATOMIC_RELAXED)) return false;\n", ""),
    "the_end_not_waited_for": ("if (!all && __atomic_load_n(&g_uart_given_up", "if (__atomic_load_n(&g_uart_given_up"),
    "given_up_for_good": ("        if (__atomic_load_n(&g_uart_given_up, __ATOMIC_RELAXED)) __atomic_store_n", "        if (0) __atomic_store_n"),
    "given_up_until_the_kernel's_own": ("        if (__atomic_load_n(&g_uart_given_up, __ATOMIC_RELAXED)) __atomic_store_n(&g_uart_given_up, false, __ATOMIC_RELAXED);\n", "",
                                        "        if (tx_offer(base, c)) return;\n", "        if (tx_offer(base, c)) { __atomic_store_n(&g_uart_given_up, false, __ATOMIC_RELAXED); return; }\n"),
    "given_up_though_it_moves": ("if (!all && put == __atomic_load_n(&g_uart_put, __ATOMIC_RELAXED))", "if (!all && put != 0xfffffffeu)"),
    "given_up_by_the_end": ("if (!all && put == __atomic_load_n(&g_uart_put, __ATOMIC_RELAXED))", "if (put == __atomic_load_n(&g_uart_put, __ATOMIC_RELAXED))"),
    "no_round_limit": ("        if (blind >= UART_TX_SPIN_MAX_ITERS) return false;\n", ""),
    "a_whole_wait_each": ("    bool waits = false;\n    uint64_t from = 0;\n", "    bool waits = false;\n    uint64_t from = 0;\n    g_uart_blind = 0;\n"),
    "blind_for_good": ("    if (__atomic_load_n(&g_uart_blind, __ATOMIC_RELAXED)) __atomic_store_n", "    if (0) __atomic_store_n"),
    "sighted_after_a_wait_alone": ("    if (__atomic_load_n(&g_uart_blind, __ATOMIC_RELAXED)) __atomic_store_n", "    if (waits) __atomic_store_n"),
    "sent_all_the_same": ("    if (room) {\n        mmio_write32(base, PL011_DR", "    {\n        mmio_write32(base, PL011_DR"),
    "offered_once": ("#define UART_TX_OFFERS 100u", "#define UART_TX_OFFERS 1u"),
    "offered_for_good": ("i < UART_TX_OFFERS && wait_for_wire", "wait_for_wire"),
    "sent_with_interrupts_on": ("        s = spin_lock_irqsave(NULL);\n", "", "    if (!alone) spin_unlock_irqrestore(NULL, s);\n", "    (void)s;\n",
                                "held = spin_trylock_raw(&g_uart_tx_lock);", "{ }"),
    "the_lock_waited_for": ("!held && i < UART_TX_LOCK_TRIES", "!held && i < 100u * UART_TX_LOCK_TRIES"),
    "the_lock_not_waited_for": ("#define UART_TX_LOCK_TRIES 10000u", "#define UART_TX_LOCK_TRIES 1u"),
    "the_lock_kept": ("    if (held) spin_unlock_raw(&g_uart_tx_lock);\n", ""),
    "a_lock_before_the_mmu": ("    if (!alone) {\n        s = ", "    {\n        s = ", "    if (!alone) spin_unlock_irqrestore", "    spin_unlock_irqrestore"),
    "waits_for_the_other": ("while (!(all ? tx_all_sent(base) : tx_room(base)))", "while (!(all ? tx_room(base) : tx_all_sent(base)))"),
    "drain_as_short": ("wait_for_wire(base, true, UART_TX_DRAIN_MAX_NS)", "wait_for_wire(base, true, UART_TX_SPIN_MAX_NS)"),
    "drain_says_yes": ("return !base || wait_for_wire(base, true, UART_TX_DRAIN_MAX_NS);", "if (base) (void)wait_for_wire(base, true, UART_TX_DRAIN_MAX_NS);\n    return true;"),
    "try_waits": ("return !base || tx_offer(base, c);", "return !base || (wait_for_wire(base, false, UART_TX_SPIN_MAX_NS) && tx_offer(base, c));",
                  "bool uart_tx_try_putc(char c) {", "static bool wait_for_wire(uintptr_t base, bool all, uint64_t longest);\n#define UART_TX_SPIN_MAX_NS (20ull * 1000ull * 1000ull)\nbool uart_tx_try_putc(char c) {"),
    "sent_and_kept_again": ("return !base || tx_offer(base, c);", "if (base && !tx_offer(base, c)) return false;\n    keep(&c, 1);\n    return true;"),
    "printed_and_not_kept": ("    keep(&c, 1);\n    wire_putc(c);", "    if (!wire()) keep(&c, 1);\n    wire_putc(c);"),
    "kept_in_a_stall": ("        __atomic_fetch_add(&g_uart_kept_aside, n, __ATOMIC_RELAXED);\n        return;\n", "        __atomic_fetch_add(&g_uart_kept_aside, n, __ATOMIC_RELAXED);\n"),
    "kept_in_the_cache_alone": ("        dc_cvac(&g_kept.text[from]);\n", ""),
    "cleaned_and_not_waited_for": ("    dc_cvac(&g_kept.written);\n    dsb_sy();\n", "    dc_cvac(&g_kept.written);\n"),
    "the_count_in_the_cache_alone": ("    dc_cvac(&g_kept.written);\n", ""),
    "the_end_of_the_text_forgotten": ("        if (to > UART_KEPT) to = UART_KEPT;                  // the text's end is not a line's\n", ""),
    "a_line_s_end_forgotten": ("if (n == 1 && *b != '\\n' && to != from + 1u) return;", "if (n == 1 && to != from + 1u) return;"),
    "a_cache_line_s_end_forgotten": ("if (n == 1 && *b != '\\n' && to != from + 1u) return;", "if (n == 1 && *b != '\\n') return;"),
    "each_character_cleaned": ("if (n == 1 && *b != '\\n' && to != from + 1u) return;", ""),
    "cleaned_before_the_mmu": ("    if (alone) return;\n", ""),
    "the_record_not_on_a_line": ("static struct uart_kept g_kept __attribute__((aligned(KEPT_LINE)));", "static struct { char x[8]; struct uart_kept k; } g_at __attribute__((aligned(64)));\n#define g_kept g_at.k"),
    "an_interrupt_without_a_line": ("if (!uart_present() || !g_uart_has_line) return;", "if (!uart_present()) return;"),
    "left_off": ("if ((cr & on) != on) mmio_write32((uintptr_t)pa, PL011_CR, cr | on);", "(void)cr, (void)on;"),
    "switched_on_anyway": ("if ((cr & on) != on) mmio_write32", "mmio_write32"),
    "on_and_nothing_else": ("PL011_CR, cr | on);", "PL011_CR, on);"),
    "not_mirrored": ("logring_put(g_mirror, at + i, b[i]);", "(void)0;"),
    "mirrored_at_one_place": ("logring_put(g_mirror, at + i, b[i]);", "logring_put(g_mirror, at, b[i]);"),
    "mirrored_with_a_line_alone": ("    if (__atomic_load_n(&g_mirrored, __ATOMIC_RELAXED))\n", "    if (__atomic_load_n(&g_mirrored, __ATOMIC_RELAXED) && (n > 1 || *b == '\\n'))\n"),
    "the_past_not_mirrored": ("logring_put(g_mirror, at, g_kept.text[at % UART_KEPT]);", "(void)at;"),
    "the_past_from_the_wrong_place": ("logring_put(g_mirror, at, g_kept.text[at % UART_KEPT]);", "logring_put(g_mirror, at, g_kept.text[at % LOGRING_PLACES]);"),
    "the_past_from_the_start": ("for (uint64_t at = end > LOGRING_PLACES ? end - LOGRING_PLACES : 0; at < end; at++)", "for (uint64_t at = 0; at < end && at < LOGRING_PLACES; at++)"),
    "never_said_to_be_mirrored": ("    __atomic_store_n(&g_mirrored, true, __ATOMIC_RELAXED);\n", ""),
    "waits_not_counted": ("if (w.began && smp_cpu_idx_self() == 0u)", "if (0)"),
    "the_last_wait_alone": ("w.before + (timer_get_counter() - w.began)", "timer_get_counter() - w.began"),
    "a_wait_inside_a_wait_twice": ("w.before + (timer_get_counter() - w.began)", "uart_waited() + (timer_get_counter() - w.began)"),
    "a_wait_before_a_wait_lost": ("    struct uart_wait w = {0};\n", "    struct uart_wait w = {0};\n    const uint64_t early = uart_waited();\n",
                                  "w.before + (timer_get_counter() - w.began)", "early + (timer_get_counter() - w.began)"),
    "a_wait_as_it_begins_lost": ("while (w.before != uart_waited());", "while (0);"),
    "from_the_last_look": ("if (!waits) *w = wait_begins();", "*w = wait_begins();"),
    "the_deadline_begins_first": ("        if (!waits) *w = wait_begins();                  // before the clock that the deadline goes by\n", "",
                                  "            from = now;\n", "            from = now;\n            *w = wait_begins();\n"),
    "each_look_is_a_wait": ("    struct uart_wait w = {0};\n", "    struct uart_wait w = wait_begins();\n"),
    "every_cpu_counted": ("w.began && smp_cpu_idx_self() == 0u", "w.began"),
    "not_counted_before_timer_init": ("w.began = timer_get_counter();", "w.began = timer_now_ns();"),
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
