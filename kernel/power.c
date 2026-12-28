// The end of the machine as a file, /ctl/power (docs/POWER-DESIGN.md).
//
// The kernel does two things that no program can: it ends the login sessions
// (proc_sessions_close) and it asks the firmware to switch off. The order around
// them -- homes unmounted, the file server stopped, then the power -- is the
// power button's driver's. devctl.c has the file; this has what its words do.

#include <thylacine/9p_attach.h>
#include <thylacine/caps.h>
#include <thylacine/cons.h>
#include <thylacine/errno.h>
#include <thylacine/joey.h>
#include <thylacine/poll.h>
#include <thylacine/power.h>
#include <thylacine/proc.h>
#include <thylacine/types.h>

#include "../arch/arm64/bcm2835_pm.h"
#include "../arch/arm64/psci.h"
#include "../arch/arm64/uart.h"

static struct poll_waiter_list g_power_waiters = POLL_WAITER_LIST_INIT;
static u32 g_power_keepers;

// Comes back only if the machine is still there.
static int firmware(bool reboot) {
    if (psci_is_ready()) return reboot ? psci_system_reset() : psci_system_off();
    bcm2835_pm_end(reboot);
    return PSCI_NOT_SUPPORTED;
}

#ifdef KERNEL_TESTS
static int (*g_firmware)(bool reboot) = firmware;
void power_firmware_for_test(int (*fn)(bool reboot)) { g_firmware = fn ? fn : firmware; }
u32  power_keepers_for_test(void) { return __atomic_load_n(&g_power_keepers, __ATOMIC_ACQUIRE); }
static int g_up = -1;
void power_up_for_test(int up) { g_up = up; }
static bool is_up(void) { return g_up < 0 ? boot_is_complete() : g_up != 0; }
#else
#define g_firmware firmware
#define is_up      boot_is_complete
#endif

void power_machine_up(void) {
    poll_waiter_list_wake(&g_power_waiters);
}

static u64 caps_of(const struct Proc *p) {
    return p ? __atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) : 0;
}

bool power_may_write(const struct Proc *p) {
    return (caps_of(p) & (CAP_POWER | CAP_HOSTOWNER)) != 0;
}

// Can p carry a shutdown through? The right alone does not do: an imperium gives it to
// programs of a session, which the hangup ends.
static bool carries(const struct Proc *p) {
    return (caps_of(p) & CAP_POWER) && proc_outlives_sessions(p);
}

bool power_keeper_open(struct Proc *p) {
    if (!carries(p)) return false;
    __atomic_fetch_or(&p->proc_flags, PROC_FLAG_POWER_KEEPER, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_power_keepers, 1u, __ATOMIC_ACQ_REL);
    return true;
}

void power_keeper_close(void) {
    __atomic_fetch_sub(&g_power_keepers, 1u, __ATOMIC_ACQ_REL);
}

static bool said(const char *buf, long n, const char *word) {
    long i = 0;
    while (i < n && word[i] && buf[i] == word[i]) i++;
    return word[i] == '\0' && (i == n || (i + 1 == n && buf[i] == '\n'));
}

static long hangup(const struct Proc *p, enum sessions_end end, long n) {
    // init would find its file server gone and fail its boot, which ends in an
    // extinction instead of a switched-off machine.
    if (!is_up()) return -(long)T_E_AGAIN;
    // A caller that is ended with its own session needs somebody else to go on.
    if (!carries(p) && __atomic_load_n(&g_power_keepers, __ATOMIC_ACQUIRE) == 0)
        return -(long)T_E_OPNOTSUPP;
    proc_sessions_close(end);
    poll_waiter_list_wake(&g_power_waiters);
    return n;
}

// A line behind all that programs have written so far, in one push: the ring drains while
// uart_puts is at its bytes, and another CPU's line got in between them.
static void tell(const char *s) {
    u8 bytes[48];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    cons_diag_line_puts(&l, s);
    cons_diag_line_say(&l);
}

// What the driver has said last is on the wire before the power goes, and this line behind it.
// The wait for the line's room and the one for the wire take two seconds each at most: a wire
// that needs more loses the rest, this line first.
static long finish(bool reboot) {
    tell(reboot ? "power: restarting\n" : "power: switching off\n");
    (void)cons_kernel_flush();
    uart_tx_drain_sync();
    (void)g_firmware(reboot);
    tell("power: the firmware refused\n");
    return -(long)T_E_OPNOTSUPP;
}

long power_write(const struct Proc *p, const char *buf, long n) {
    if (!power_may_write(p)) return -(long)T_E_ACCES;
    if (said(buf, n, "hangup off"))    return hangup(p, SESSIONS_END_OFF, n);
    if (said(buf, n, "hangup reboot")) return hangup(p, SESSIONS_END_REBOOT, n);
    if (said(buf, n, "off"))           return finish(false);
    if (said(buf, n, "reboot"))        return finish(true);
    return -(long)T_E_INVAL;
}

// What a shutdown waits for: the homes, the programs that were ended, and what one that was
// killed in its last close left for the kernel to write. A program leaves that before it is
// no longer counted, so the programs are looked at first.
static u32 unfinished(void) {
    u32 left = proc_sessions_left();
    return left + p9_closer_jobs_left();
}

size_t power_format(const struct Proc *reader, char *buf, size_t cap) {
    (void)reader;
    enum sessions_end end = proc_sessions_end();
    const char *s = end == SESSIONS_OPEN ? (is_up() ? "open" : "starting")
                  : end == SESSIONS_END_OFF ? "closing off " : "closing reboot ";
    char num[10];
    size_t digits = 0, n = 0;
    if (end != SESSIONS_OPEN) {
        u32 left = unfinished();
        do { num[digits++] = (char)('0' + left % 10u); left /= 10u; } while (left);
    }
    while (*s && n < cap) buf[n++] = *s++;
    while (digits && n < cap) buf[n++] = num[--digits];
    if (n < cap) buf[n++] = '\n';
    return n;
}

// Listed first, looked at second: a hangup, and the end of the start, set the
// state and then walk the list, so they find the hook or the look finds the state.
short power_poll(short events, struct poll_waiter *pw) {
    if (pw) poll_waiter_list_register(&g_power_waiters, pw);
    short ready = 0;
    if (proc_sessions_end() != SESSIONS_OPEN) ready |= POLLIN;
    if (is_up())                              ready |= POLLOUT;
    return (short)(events & ready);
}
