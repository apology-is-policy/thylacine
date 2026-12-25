// The end of the machine as a file, /ctl/power (docs/POWER-DESIGN.md).

#ifndef THYLACINE_POWER_H
#define THYLACINE_POWER_H

#include <thylacine/types.h>

struct Proc;
struct poll_waiter;

// Whether `p` may open the file for writing, and write it: CAP_POWER or
// CAP_HOSTOWNER. NULL -> no.
bool power_may_write(const struct Proc *p);

// One word, whole: "hangup off", "hangup reboot", "off", "reboot", each with or
// without a newline. Returns n, or -T_E_ACCES, -T_E_INVAL, -T_E_AGAIN (a hangup
// while the machine is still starting), or -T_E_OPNOTSUPP: this machine has no such
// firmware call, or (a hangup) neither the caller nor anybody who has the file open
// would carry the shutdown through. "off" and "reboot" return only then.
long power_write(const struct Proc *p, const char *buf, long n);

// "starting", "open", or "closing off N" / "closing reboot N", with a newline. N counts the
// homes that are not taken down yet, the programs that have been ended and are still there,
// and the closes that the kernel still does for a program that is gone.
size_t power_format(const struct Proc *reader, char *buf, size_t cap);

// POLLOUT once the machine is up, so that a hangup is taken; POLLIN once it is
// closing.
short power_poll(short events, struct poll_waiter *pw);

// The machine is up: called once, after boot_is_complete() has become true.
void power_machine_up(void);

// An open for writing by a holder of CAP_POWER whom no closing of the sessions ends is a
// keeper: a program that will carry a shutdown through which somebody else asks for.
bool power_keeper_open(const struct Proc *p);   // false: no keeper, nothing counted
void power_keeper_close(void);

#ifdef KERNEL_TESTS
// Stands in for the firmware; NULL gives it back.
void power_firmware_for_test(int (*fn)(bool reboot));
u32  power_keepers_for_test(void);
// Stands in for boot_is_complete(): 0 or 1; -1 gives it back.
void power_up_for_test(int up);
#endif

#endif // THYLACINE_POWER_H
