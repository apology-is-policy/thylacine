// PL031 real-time clock -- the anchor of CLOCK_REALTIME.
//
// Per ARCHITECTURE.md §22.6 (wall clock + monotonic time) + §22.2 (DTB-driven
// hardware discovery). The ARM PrimeCell PL031 (DDI 0224) is the QEMU virt
// real-time clock; its 32-bit Data Register (RTCDR, offset 0x000) reads the
// current time as seconds since the Unix epoch (QEMU loads it from the host
// clock at reset). The kernel reads it at boot to seed the wall-clock anchor
// (timer_set_wallclock_anchor); thereafter CLOCK_REALTIME advances off the fast
// monotonic counter (CNTVCT).
//
// The chip runs on while a virtual machine stands still, and the counter does
// not. So the kernel looks at it again once a minute (kernel/clockwatch.c), when
// its alarm rings or at a deadline of its own. The chip is never set.

#ifndef THYLACINE_ARCH_ARM64_RTC_H
#define THYLACINE_ARCH_ARM64_RTC_H

#include <thylacine/types.h>

// Read the wall-clock epoch (Unix seconds) from the PL031 that the device tree names
// ("arm,pl031"), and keep it mapped for the calls below.
//
// Returns the epoch in seconds, or 0 when no plausible wall clock is readable: no such node,
// registers that cannot be used (fewer than the driver touches, out of the CPU's reach, over
// memory), or a value outside [2020, 2100). 0 is the FAIL-SOFT signal: the caller anchors
// CLOCK_REALTIME to the epoch so a 0 yields "1970 + uptime" rather than a fabricated time,
// and CLOCK_MONOTONIC is unaffected.
//
// Call ONCE at boot, AFTER dtb_init() and AFTER the MMU + vmalloc are up
// (mmu_map_mmio is live) -- i.e. alongside / just after timer_init().
u64 rtc_read_epoch_seconds(void);

// Whether there is a chip: the device tree names it and its registers can be used.
bool rtc_present(void);

// The chip's time now, with the same 0 for "none". The mapping is the boot read's:
// before that read, and without a chip, 0.
u64 rtc_now_seconds(void);

// The interrupt line of that same chip. False when it has none that the kernel can take.
bool rtc_alarm_line(u32 *intid, bool *level);

// The alarm, for whoever handles that line and nobody else. rtc_alarm_in has the chip raise its interrupt line in `seconds`, on its
// own time, and takes back what an earlier alarm left; rtc_alarm_clear, for the
// interrupt's handler, lowers the line. Without a chip both do nothing. An alarm can be
// lost: a machine that is restored from a saved state after the alarm's time has one
// that rings in 136 years (QEMU computes it modulo 2^32).
void rtc_alarm_in(u32 seconds);
void rtc_alarm_clear(void);

#ifdef KERNEL_TESTS
// What rtc_now_seconds adds to the chip's time.
s64 rtc_skew_for_test(s64 seconds);       // answers the one before

// The alarm's two registers: when it rings, and whether the interrupt is let out.
struct rtc_alarm { u32 at, on; };
struct rtc_alarm rtc_alarm_for_test(void);
void rtc_alarm_put_for_test(struct rtc_alarm a);
#endif // KERNEL_TESTS

#endif // THYLACINE_ARCH_ARM64_RTC_H
