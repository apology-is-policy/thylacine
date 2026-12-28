// PL031 real-time clock (LS-K): the wall-clock epoch, and the alarm.
// See rtc.h + ARCHITECTURE.md §22.6.

#include "rtc.h"

#include "gic.h"
#include "mmio.h"

#include <stdint.h>
#include <thylacine/dtb.h>
#include <thylacine/mmio_handle.h>
#include <thylacine/page.h>

// PL031 register layout (ARM PrimeCell RTC TRM, ARM DDI 0224).
#define PL031_DR        0x000u   // RTCDR: data register (current count, RO)
#define PL031_MR        0x004u   // RTCMR: match register, the alarm's time
#define PL031_IMSC      0x010u   // RTCIMSC: bit 0 lets the interrupt out
#define PL031_MIS       0x018u   // RTCMIS: bit 0 is the line
#define PL031_ICR       0x01cu   // RTCICR: a 1 in bit 0 clears it
#define PL031_SPAN      (PL031_ICR + 4u)

// Plausibility window: [2020-01-01, 2100-01-01). A real PL031 returns the host's
// Unix time (inside this); a dead/absent MMIO slot reads 0 (below the floor) OR
// floats to 0xFFFFFFFF = 4294967295 s = year 2106 (above the ceiling) -- the
// classic undriven-bus all-ones pattern. EITHER side -> "no wall clock" ->
// fail-soft to 0, so CLOCK_REALTIME reads 1970 + uptime (the honest signal)
// instead of a fabricated plausible-but-wrong time. The ceiling closes the
// high-garbage leg the low floor alone missed (LS-K audit F2).
#define RTC_EPOCH_FLOOR   1577836800ull  // 2020-01-01T00:00:00Z
#define RTC_EPOCH_CEILING 4102444800ull  // 2100-01-01T00:00:00Z

// The chip that the device tree names; NULL without one. Written at the boot read, before
// any other CPU runs.
static volatile u8 *g_rtc;
static u32 g_rtc_node;

#ifdef KERNEL_TESTS
static s64 g_rtc_skew;
s64 rtc_skew_for_test(s64 seconds) { return __atomic_exchange_n(&g_rtc_skew, seconds, __ATOMIC_RELAXED); }

struct rtc_alarm rtc_alarm_for_test(void) {
    return (struct rtc_alarm){ .at = io_read32(g_rtc + PL031_MR), .on = io_read32(g_rtc + PL031_IMSC) };
}

void rtc_alarm_put_for_test(struct rtc_alarm a) {
    io_write32(g_rtc + PL031_MR, a.at);
    io_write32(g_rtc + PL031_IMSC, a.on);
}
#endif

static u64 read_seconds(volatile u8 *rtc) {
    u64 secs = io_read32(rtc + PL031_DR);
#ifdef KERNEL_TESTS
    secs += (u64)__atomic_load_n(&g_rtc_skew, __ATOMIC_RELAXED);
#endif
    if (secs < RTC_EPOCH_FLOOR || secs > RTC_EPOCH_CEILING)
        return 0;   // outside [2020, 2100) -> implausible -> fail-soft
    return secs;
}

bool rtc_present(void) { return g_rtc != NULL; }

u64 rtc_now_seconds(void) { return g_rtc ? read_seconds(g_rtc) : 0; }

bool rtc_alarm_line(u32 *intid, bool *level) {
    return g_rtc && dtb_node_spi(g_rtc_node, gic_node(), intid, level);
}

void rtc_alarm_clear(void) {
    if (!g_rtc) return;
    io_write32(g_rtc + PL031_ICR, 1u);
    // The line is down when the chip has answered, before the handler's caller ends the
    // interrupt.
    (void)io_read32(g_rtc + PL031_MIS);
}

void rtc_alarm_in(u32 seconds) {
    if (!g_rtc) return;
    rtc_alarm_clear();
    io_write32(g_rtc + PL031_MR, io_read32(g_rtc + PL031_DR) + seconds);
    io_write32(g_rtc + PL031_IMSC, 1u);
}

u64 rtc_read_epoch_seconds(void) {
    u64 pa, size;
    if (!dtb_first_enabled("arm,pl031", &g_rtc_node)) return 0;
    if (dtb_node_reg(g_rtc_node, 0, &pa, &size) != DTB_REG_OK || size < PL031_SPAN || (pa & 3u) != 0) return 0;
    g_rtc = kobj_mmio_map_kernel(pa, PL031_SPAN);
    return rtc_now_seconds();
}
