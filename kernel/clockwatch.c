// The wall clock follows the clock chip when the machine stood still (ARCH 22.6, vote M146).
//
// CLOCK_REALTIME is the CPU's counter and an offset. While a virtual machine is stopped, or
// the computer under it sleeps, the counter stands and the clock chip runs on, so the wall
// clock would stay behind for as long as the machine was away. Once a minute this thread has
// the two compared (timer_wallclock_look), which steps the wall clock by what the chip ran
// alone.
//
// Two things end its wait. The chip's alarm rings by the chip's own time, so after a stop it
// rings at once. A deadline on the counter covers the alarm that does not come: a chip whose
// interrupt the device tree does not name, or a machine restored from a saved state, whose
// alarm was over before it was there. Then the look comes within a minute.
//
// The interrupt only wakes the thread: a step walks a list of sleepers, which has no bound
// that an interrupt handler could afford.

#include <thylacine/clockwatch.h>

#include <thylacine/dtb.h>
#include <thylacine/extinction.h>
#include <thylacine/irqfwd.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/thread.h>
#include <thylacine/visibility.h>

#include "../arch/arm64/gic.h"
#include "../arch/arm64/rtc.h"
#include "../arch/arm64/timer.h"
#include "../arch/arm64/uart.h"

#define CLOCKWATCH_PERIOD_S 60u

static struct Rendez g_clockwatch_rendez = RENDEZ_INIT;
static bool g_alarm_rang;   // set by the interrupt, taken back by the thread
static bool g_alarm_ours;   // the chip's interrupt is handled here; else its alarm is left alone
static u32 g_alarm_line;    // that interrupt, which nobody else can claim; 0 without one
static bool g_alarm_level;

static int alarm_rang(void *arg) {
    (void)arg;
    return __atomic_load_n(&g_alarm_rang, __ATOMIC_ACQUIRE) ? 1 : 0;
}

static void clockwatch_irq(u32 intid, void *arg) {
    (void)intid;
    (void)arg;
    rtc_alarm_clear();
    __atomic_store_n(&g_alarm_rang, true, __ATOMIC_RELEASE);
    (void)wakeup(&g_clockwatch_rendez);
}

#ifdef KERNEL_TESTS
bool clockwatch_alarm_ours_for_test(bool ours) {
    const bool was = g_alarm_ours;
    g_alarm_ours = ours;
    return was;
}
#endif

// One turn: sleep until the chip has counted `seconds`, or the counter one more, and look.
// True when it was the chip.
VISIBLE_IF_KERNEL_TESTS
bool clockwatch_turn(u32 seconds) {
    // Taken back before the alarm is set: one that rings after this is not lost, and one
    // that rang before it costs a look too many.
    __atomic_store_n(&g_alarm_rang, false, __ATOMIC_RELEASE);
    if (g_alarm_ours) rtc_alarm_in(seconds);
    // A second later than the alarm, so that one minute has one look.
    int end = tsleep(&g_clockwatch_rendez, alarm_rang, NULL,
                     timer_now_ns() + (seconds + 1u) * 1000000000ull);
    (void)timer_wallclock_look();
    return end == TSLEEP_AWOKEN;
}

static void clockwatch_main(void) {
    for (;;) (void)clockwatch_turn(CLOCKWATCH_PERIOD_S);
}

void clockwatch_reserve(void) {
    u32 intid;
    if (rtc_alarm_line(&intid, &g_alarm_level) && irqfwd_reserve(intid)) g_alarm_line = intid;
}

void clockwatch_init(void) {
    if (!rtc_present()) {
        uart_puts("  clock: no clock chip to compare it with\n");
        return;
    }
    g_alarm_ours = g_alarm_line != 0;
    if (g_alarm_ours) {
        if (g_alarm_level) gic_set_spi_level_triggered(g_alarm_line);
        else               gic_set_spi_edge_triggered(g_alarm_line);
        // Nothing raises the line before the first turn sets an alarm.
        rtc_alarm_clear();
        if (!gic_attach(g_alarm_line, clockwatch_irq, NULL) || !gic_enable_irq(g_alarm_line))
            extinction("clockwatch_init: no interrupt for the clock chip");
    }
    uart_puts("  clock: compared with the clock chip once a minute (");
    if (g_alarm_ours) { uart_puts("its alarm is INTID "); uart_putdec((u64)g_alarm_line); }
    else       uart_puts("no alarm");
    uart_puts(")\n");
}

void clockwatch_start(void) {
    if (!rtc_present()) return;
    struct Thread *t = thread_create(kproc(), clockwatch_main);
    if (!t) extinction("clockwatch_start: no thread");
    ready(t);
}
