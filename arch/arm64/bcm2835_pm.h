// The power block of the BCM2835 and of what came after it, the Raspberry Pi 4 among it. Its
// watchdog is what restarts such a board and switches it off: it has no PSCI unless
// somebody loads one.

#ifndef THYLACINE_ARCH_ARM64_BCM2835_PM_H
#define THYLACINE_ARCH_ARM64_BCM2835_PM_H

#include <thylacine/types.h>

#define BCM2835_PM_COMPAT "brcm,bcm2835-pm-wdt"

// Finds it in the device tree. Once, before the machine is up.
void bcm2835_pm_init(void);
bool bcm2835_pm_present(void);

// Ends the machine: it starts anew, or firmware is told to halt. A halted board has its rails on
// still; to cut them is its power controller's. Comes back only if the machine is there a
// tenth of a second later.
void bcm2835_pm_end(bool reboot);

#endif // THYLACINE_ARCH_ARM64_BCM2835_PM_H
