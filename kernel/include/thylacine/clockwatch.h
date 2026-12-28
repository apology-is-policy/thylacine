// The kernel thread that keeps the wall clock to the clock chip's (ARCH 22.6).
#ifndef THYLACINE_CLOCKWATCH_H
#define THYLACINE_CLOCKWATCH_H

#include <thylacine/types.h>

// Keep the chip's interrupt from everybody else, if the device tree names one: once at boot,
// with the kernel's other reservations and before the MSI frames are looked at.
void clockwatch_reserve(void);

// Handle it: once, after that.
void clockwatch_init(void);

// Start the thread: once, after that, when kproc can have threads. Extincts without memory,
// as the boot's other threads do.
void clockwatch_start(void);

#ifdef KERNEL_TESTS
// One turn of the thread, for a test that runs before there is one: sets the alarm, sleeps
// for it or its deadline a second later, looks. True when the alarm ended the sleep.
bool clockwatch_turn(u32 seconds);
// Whether the chip's interrupt is handled here, as of now; answers what it was.
bool clockwatch_alarm_ours_for_test(bool ours);
#endif // KERNEL_TESTS

#endif // THYLACINE_CLOCKWATCH_H
