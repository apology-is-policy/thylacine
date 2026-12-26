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

// Read the wall-clock epoch (Unix seconds) from the PL031 RTC. Discovers the
// device via the DTB ("arm,pl031") with the QEMU-virt fixed-base fallback
// (0x09010000) -- the same I-15 pattern PL011 uses; the fallback is the
// argued exception for the primary v1.0 target. Maps the MMIO via
// mmu_map_mmio and reads RTCDR (offset 0).
//
// Returns the epoch in seconds, or 0 when no plausible wall clock is readable:
// no DTB "arm,pl031" node (and a fallback read outside the [2020, 2100) window),
// or a map failure. 0 is the FAIL-SOFT signal: the caller anchors CLOCK_REALTIME
// to the epoch so a 0 yields "1970 + uptime" rather than a fabricated time, and
// CLOCK_MONOTONIC is unaffected.
//
// Fail-soft scope: an ABSENT node or an IMPLAUSIBLE value (outside the window)
// returns 0 without extincting -- the realistic "no RTC" cases. A MALFORMED DTB
// reg (an unaligned or oversized `pa`/`size`) is a trusted-input violation
// (I-15: the DTB is the source of hardware truth) and may extinct inside
// `mmu_map_mmio`, consistent with the kernel's posture on a corrupt hardware
// description -- the `if (!kva)` map-failure arm only catches the size==0 path,
// which the caller makes unreachable.
//
// Call ONCE at boot, AFTER dtb_init() and AFTER the MMU + vmalloc are up
// (mmu_map_mmio is live) -- i.e. alongside / just after timer_init().
u64 rtc_read_epoch_seconds(void);

// Whether the device tree names the chip. All that follows is for such a chip only: the
// boot read's fixed address is read that once and never again, nor is it written to.
bool rtc_present(void);

// The chip's time now, with the same 0 for "none". The mapping is the boot read's:
// before that read, and without a chip, 0.
u64 rtc_now_seconds(void);

// The alarm. rtc_alarm_in has the chip raise its interrupt line in `seconds`, on its
// own time, and takes back what an earlier alarm left; rtc_alarm_clear, for the
// interrupt's handler, lowers the line. Without a chip both do nothing. An alarm can be
// lost: a machine that is restored from a saved state after the alarm's time has one
// that rings in 136 years (QEMU computes it modulo 2^32).
void rtc_alarm_in(u32 seconds);
void rtc_alarm_clear(void);

#ifdef KERNEL_TESTS
// What rtc_now_seconds adds to the chip's time.
s64 rtc_skew_for_test(s64 seconds);       // answers the one before
#endif // KERNEL_TESTS

#endif // THYLACINE_ARCH_ARM64_RTC_H
