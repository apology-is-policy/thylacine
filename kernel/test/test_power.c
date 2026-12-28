// /ctl/power (kernel/power.c, docs/POWER-DESIGN.md): its words, who may say them,
// whom a hangup ends, and what the file tells.
//
// The Procs are made up and have no thread, so ending one sets its
// group_exit_msg and nothing more; two tests spawn real ones. Every test
// measures, puts the machine back to open and takes its Procs out, and asserts
// last: a test that stopped half way would leave a system that refuses its first
// login. The suite runs while the machine is starting, so a test that hangs up
// says that it is up.

#include "test.h"

#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uart.h"

#include <thylacine/caps.h>
#include <thylacine/cons.h>
#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/notes.h>
#include <thylacine/poll.h>
#include <thylacine/power.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#define USER 1000u

static u32 g_offs, g_reboots, g_unsent, g_sent;
static u8 g_wire[UART_TEST_TX_SUNK];                 // the last that a slow wire took before the power went
static int fake_firmware(bool reboot) {
    g_unsent = cons_test_tx_ring_count();
    g_sent = uart_test_tx_sunk(g_wire, sizeof g_wire);
    if (reboot) g_reboots++; else g_offs++;
    return -1;
}

static long say(const struct Proc *p, const char *w) {
    long n = 0;
    while (w[n]) n++;
    return power_write(p, w, n);
}

static bool reads(const char *want) {
    char b[64];
    size_t n = power_format(NULL, b, sizeof b), i = 0;
    while (i < n && want[i] && b[i] == want[i]) i++;
    return i == n && !want[i];
}

static struct Proc *mk(struct Proc *parent, u32 principal) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->principal_id = principal;
    p->sid = p->pgid = 0;
    if (parent) proc_test_link_child(parent, p); else proc_test_link(p);
    return p;
}

static void drop(struct Proc *p) {
    if (!p) return;
    proc_test_unlink(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// The power button's driver: the right, and nothing that a closing ends.
static void as_driver(struct Proc *p) {
    p->caps         = CAP_POWER;
    p->principal_id = PRINCIPAL_SYSTEM;
}

static bool ended(const struct Proc *p) {
    return p->group_exit_msg != NULL;
}

// It has closed its files. Its parent has not reaped it.
static void dies(struct Proc *p) {
    p->state = PROC_STATE_ZOMBIE;
}

// init -- login -- shell (leads the session, and may post a service) -- program
//      |        |- home (the home's server)
//      |        |- push (a user's program that login waits for)
//      |        `- young (leads a session, and has not taken its user's identity yet)
//      |- idle (a login at its prompt)
//      |- stray (a user's program that left the session; its parent is gone)
//      |- nobody (runs as none and posts a service, but no login started it)
//      `- service (the system's)
struct tree {
    struct Proc *init, *login, *shell, *program, *home, *idle, *stray, *service;
    struct Proc *push, *young, *nobody;
    struct Proc *was_init;
    bool         made, armed, marked;
};

static void tree_make(struct tree *t) {
    *t = (struct tree){ 0 };
    power_up_for_test(1);
    t->was_init = proc_init_proc();
    t->init     = mk(NULL, PRINCIPAL_SYSTEM);
    if (!t->init) return;
    t->login    = mk(t->init, PRINCIPAL_SYSTEM);
    t->idle     = mk(t->init, PRINCIPAL_SYSTEM);
    t->stray    = mk(t->init, USER);
    t->service  = mk(t->init, PRINCIPAL_SYSTEM);
    t->nobody   = mk(t->init, PRINCIPAL_SYSTEM);
    if (!t->login || !t->idle || !t->stray || !t->service || !t->nobody) return;
    t->shell    = mk(t->login, PRINCIPAL_SYSTEM);
    t->home     = mk(t->login, PRINCIPAL_SYSTEM);
    t->push     = mk(t->login, PRINCIPAL_SYSTEM);
    t->young    = mk(t->login, PRINCIPAL_SYSTEM);
    if (!t->shell || !t->home || !t->push || !t->young) return;
    t->program  = mk(t->shell, USER);
    if (!t->program) return;
    proc_mark_session_registry(t->init);
    proc_mark_session_registry(t->login);
    proc_mark_session_registry(t->idle);
    proc_test_set_init(t->init);
    t->shell->sid   = (u32)t->shell->pid;
    t->program->sid = (u32)t->shell->pid;
    t->stray->sid   = (u32)t->stray->pid;
    t->home->sid    = t->push->sid = (u32)t->login->pid;
    t->young->sid   = (u32)t->young->pid;
    t->armed = proc_arm_session_hangup(t->shell) && proc_arm_session_hangup(t->young);
    // In the order of the spawn: the perms, then the identity.
    proc_mark_may_post_service(t->shell);
    proc_mark_may_post_service(t->home);
    proc_mark_may_post_service(t->nobody);
    t->marked = proc_spawn_identity(t->shell, USER, USER, NULL, 0) &&
        proc_spawn_identity(t->home, USER, USER, NULL, 0) &&
        proc_spawn_identity(t->push, USER, USER, NULL, 0) &&
        proc_spawn_identity(t->nobody, PRINCIPAL_NONE, GID_NONE, NULL, 0) &&
        (t->home->proc_flags & PROC_FLAG_HOME_SERVER) &&
        !((t->shell->proc_flags | t->push->proc_flags | t->nobody->proc_flags) & PROC_FLAG_HOME_SERVER);
    t->made  = true;
}

static void tree_drop(struct tree *t) {
    power_up_for_test(-1);
    proc_test_set_init(t->was_init);
    drop(t->program);
    drop(t->home);
    drop(t->shell);
    drop(t->push);
    drop(t->young);
    drop(t->nobody);
    drop(t->service);
    drop(t->stray);
    drop(t->idle);
    drop(t->login);
    drop(t->init);
}

void test_power_words(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    as_driver(p);
    g_offs = g_reboots = 0;
    power_firmware_for_test(fake_firmware);

    static const char *const bad[] = {
        "", "\n", "o", "of", "offf", "off ", " off", "OFF", "off\n\n", "off\nx", "reboo", "reboots",
        "hangup", "hangup ", "hangup of", "hangup  off", "hangup off off", "hangup\noff",
    };
    u32 taken = 0;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        if (say(p, bad[i]) != -(long)T_E_INVAL) taken++;
    const bool quiet = g_offs == 0 && g_reboots == 0 && proc_sessions_end() == SESSIONS_OPEN;

    // What a program wrote last lies in the ring when the word comes, and the kernel's own lines
    // go behind it there, each whole.
    static const u8 last[] = "power.words: the last line of a program\n";
    static const u8 told[] = "program\npower: switching off\r\npower: the firmware refused\r\n";
    static u8 ring[256];
    (void)cons_kernel_flush();
    uart_test_tx_stall(true);
    (void)cons_output_write(last, (long)sizeof last - 1);
    const u32 waits = uart_test_tx_waits_out();
    const long unread = say(p, "off");
    const u32 waited = uart_test_tx_waits_out() - waits;
    const bool lies = g_unsent != 0;
    const u32 held = cons_test_tx_ring_peek(ring, sizeof ring);
    (void)say(p, "off");
    const u32 again = uart_test_tx_waits_out() - waits - waited;
    uart_test_tx_stall(false);
    u32 same = 0;
    while (same < sizeof told - 1 && same < held && ring[held - 1 - same] == told[sizeof told - 2 - same]) same++;
    long off = say(p, "off");
    const bool sent = g_unsent == 0;
    long off_nl = say(p, "off\n");
    const u32 offs = g_offs, stray = g_reboots;
    long re = say(p, "reboot"), re_nl = say(p, "reboot\n");
    const u32 reboots = g_reboots;
    const bool still_open = proc_sessions_end() == SESSIONS_OPEN;
    power_firmware_for_test(NULL);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_EXPECT_EQ(taken, 0u, "anything but a whole word is EINVAL");
    TEST_ASSERT(quiet, "and does nothing");
    TEST_ASSERT(off == -(long)T_E_OPNOTSUPP && off_nl == off && unread == off, "off: the firmware's refusal is EOPNOTSUPP");
    TEST_ASSERT(lies && sent, "what was written before goes to the wire before the power goes");
    TEST_EXPECT_EQ(same, (u32)sizeof told - 1, "the kernel's lines go behind it through the ring");
    TEST_ASSERT(waited != 0u && again == 1u, "a wire that nobody reads is waited for, but at the next try only for the UART's own last bytes");
    TEST_ASSERT(offs == 4 && stray == 0, "off asks the firmware to switch off, each time");
    TEST_ASSERT(re == -(long)T_E_OPNOTSUPP && re_nl == re, "reboot: likewise");
    TEST_EXPECT_EQ(reboots, 2u, "reboot asks it to start anew");
    TEST_ASSERT(still_open, "neither closes the sessions");
}

static u8 g_ahead[512];
static void write_behind(void) { (void)cons_output_write(g_ahead, 16); }
static void write_all_the_room(void) { (void)cons_output_write(g_ahead, 32); }
static void take_20_ms(void) {
    const u64 begun = timer_now_ns();
    while (timer_now_ns() - begun < 20ull * 1000ull * 1000ull) {}
}

// The switch-off with `ahead` bytes in the ring and a wire that takes `a_wait` of them each time
// that it is waited for. How many bytes went out behind the line, or -1 if it is not on the wire.
static long off_on_a_slow_wire(const struct Proc *p, u32 ahead, u32 a_wait, void (*behind)(void), u32 *waits) {
    static const u8 line[] = "power: switching off\r\n";
    const u32 n = sizeof line - 1, cap = cons_test_tx_ring_capacity();
    for (u32 i = 0; i < sizeof g_ahead; i++) g_ahead[i] = (u8)' ';
    (void)cons_kernel_flush();
    uart_test_tx_stall(true);
    uart_test_tx_sink(a_wait, behind);
    for (u32 left = ahead; left;) {
        const u32 now = left < sizeof g_ahead ? left : (u32)sizeof g_ahead;
        (void)cons_output_write(g_ahead, (long)now);
        left -= now;
    }
    const bool there = cons_test_tx_ring_count() == ahead;
    const u32 before = uart_test_tx_waits_out();
    (void)say(p, "off");
    *waits = uart_test_tx_waits_out() - before;
    cons_test_tx_ring_free(cap, true);               // spaces, and the line of the refusal
    uart_test_tx_stall(false);
    for (long at = (long)g_sent - (long)n; there && at >= 0; at--) {
        u32 same = 0;
        while (same < n && g_wire[at + (long)same] == line[same]) same++;
        if (same == n) return (long)g_sent - (long)n - at;
    }
    return -1;
}

// A wait for the wire runs out on one that is read too, since the ring fills the FIFO again.
// Then the ring still goes out before the power goes, however full it was, and no longer than
// for what lay in it: programs may write on. A wire that would take four seconds gets two.
void test_power_slow_wire(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    as_driver(p);
    power_firmware_for_test(fake_firmware);
    u32 slow_waits, full_waits, busy_waits, flood_waits, late_waits;
    const long slow = off_on_a_slow_wire(p, 200, 16, NULL, &slow_waits);
    const u32 slow_left = g_unsent;
    const long full = off_on_a_slow_wire(p, cons_test_tx_ring_capacity(), 1024, NULL, &full_waits);
    const u32 full_left = g_unsent;
    const long busy = off_on_a_slow_wire(p, 200, 16, write_behind, &busy_waits);
    const long flood = off_on_a_slow_wire(p, cons_test_tx_ring_capacity(), 32, write_all_the_room, &flood_waits);
    (void)off_on_a_slow_wire(p, 200, 1, take_20_ms, &late_waits);
    const u32 late_left = g_unsent;
    power_firmware_for_test(NULL);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(slow == 0 && slow_left == 0, "a slow wire has the line last, and all before it");
    TEST_EXPECT_EQ(slow_waits, 222u / 16 + 1 + 1, "after as many waits as that takes, and the one for the last bytes");
    TEST_ASSERT(full == 0 && full_left == 0, "a full ring is waited for, and the line goes through it");
    TEST_ASSERT(busy >= 0 && busy < 32, "a wire that programs write to all the time has the line whole");
    TEST_ASSERT(busy_waits < 20, "and what they write behind it is not waited for");
    TEST_ASSERT(flood >= 0 && flood <= 32, "nor does a program that takes each byte of room keep the line out");
    TEST_ASSERT(late_waits > 2 && late_waits <= 102 && late_left != 0, "the power goes after two seconds, whatever is left");
}

void test_power_right(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    g_offs = g_reboots = 0;
    power_firmware_for_test(fake_firmware);
    p->principal_id = PRINCIPAL_SYSTEM;
    p->caps = (CAP_ALL | CAP_ELEVATION_ONLY) & ~(CAP_POWER | CAP_HOSTOWNER);
    const long no_off = say(p, "off"), no_hangup = say(p, "hangup off"), no_word = say(p, "x");
    const bool untouched = g_offs == 0 && proc_sessions_end() == SESSIONS_OPEN;
    const bool may_not = !power_may_write(p) && !power_may_write(NULL) && say(NULL, "off") == no_off;
    as_driver(p);
    const bool power = power_may_write(p) && say(p, "off") == -(long)T_E_OPNOTSUPP && g_offs == 1;
    p->caps = CAP_HOSTOWNER;
    const bool owner = power_may_write(p) && say(p, "off") == -(long)T_E_OPNOTSUPP && g_offs == 2;
    power_firmware_for_test(NULL);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(no_off == -(long)T_E_ACCES && no_hangup == no_off && no_word == no_off,
        "the system's identity and every other capability: EACCES");
    TEST_ASSERT(untouched, "and nothing is done");
    TEST_ASSERT(may_not, "nobody at all: likewise");
    TEST_ASSERT(power, "CAP_POWER alone may");
    TEST_ASSERT(owner, "CAP_HOSTOWNER alone may");
    TEST_ASSERT((CAP_ALL & CAP_POWER) && !(CAP_ELEVATION_ONLY & CAP_POWER),
        "CAP_POWER is fork-grantable");
}

void test_power_hangup_ends_sessions(void) {
    struct tree t;
    tree_make(&t);
    struct Proc *p = proc_alloc();
    if (p) as_driver(p);
    // One that had begun to exit by itself when the hangup came.
    if (t.made) t.stray->proc_flags |= PROC_FLAG_EXIT_CLOSING;
    const u32 before = proc_sessions_left();
    const bool open = reads("open\n");
    const long rc = p ? say(p, "hangup off") : 0;
    const bool closing = reads("closing off 7\n");
    bool shell = false, program = false, stray = false, spared = false, hup = false;
    bool push = false, young = false, nobody = false, forced = false;
    if (t.made) {
        shell   = ended(t.shell);
        program = ended(t.program);
        stray   = ended(t.stray);
        spared  = !ended(t.home) && !ended(t.login) && !ended(t.idle) && !ended(t.service) &&
                  !ended(t.init) && !ended(kproc());
        hup     = t.shell->group_term_sig == NOTE_SIG_HUP && t.stray->group_term_sig == NOTE_SIG_HUP;
        push    = ended(t.push);
        young   = ended(t.young);
        nobody  = ended(t.nobody);
        forced  = (t.shell->proc_flags | t.stray->proc_flags) & PROC_FLAG_EXIT_CLOSE_FORCED;
    }
    // The login has unmounted the home and reaped its server and its shell.
    bool gone = false, corpse = false, ending = false;
    if (t.made) {
        drop(t.program); drop(t.shell); drop(t.push); drop(t.young);
        t.program = t.shell = t.push = t.young = NULL;
        ending = reads("closing off 3\n");
        dies(t.stray); dies(t.nobody);
        dies(t.home);
        corpse = reads("closing off 1\n");
        drop(t.home);
        t.home = NULL;
        gone = reads("closing off 0\n");
    }
    proc_sessions_reopen_for_test();
    tree_drop(&t);
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }

    TEST_ASSERT(t.made && p, "the Procs");
    TEST_ASSERT(t.armed, "an open machine arms a session");
    TEST_ASSERT(t.marked, "the home's server is marked, and nobody else");
    TEST_EXPECT_EQ(before, 1u, "one login has a child; the idle one and init do not count");
    TEST_ASSERT(open, "the file says open");
    TEST_EXPECT_EQ(rc, 10L, "hangup takes the word");
    TEST_ASSERT(shell, "a session's leader is ended");
    TEST_ASSERT(program, "a program of its session is ended");
    TEST_ASSERT(stray, "a user's program outside every session is ended, though init is its parent");
    TEST_ASSERT(spared, "the home's server, the logins and the system's programs are not");
    TEST_ASSERT(push, "a login's child that serves no home is ended");
    TEST_ASSERT(young, "so is a leader that has not taken its identity yet");
    TEST_ASSERT(nobody, "and who runs as none");
    TEST_ASSERT(hup, "by the hangup note");
    TEST_ASSERT(!forced, "which leaves each its last close, one that is under way too");
    TEST_ASSERT(closing, "the file says closing, and counts one session and the six that were ended");
    TEST_ASSERT(ending, "who is in no session is waited for too, until its files are closed");
    TEST_ASSERT(corpse, "one still while the server is dead and not reaped");
    TEST_ASSERT(gone, "and none once the login has no child");
}

// A login that dies before its session leaves both to init.
void test_power_login_died(void) {
    struct tree t;
    tree_make(&t);
    struct Proc *p = proc_alloc();
    bool spared = false, shell = false, one = false, none = false;
    if (t.made && p) {
        as_driver(p);
        proc_test_unlink(t.home);  proc_test_link_child(t.init, t.home);
        proc_test_unlink(t.shell); proc_test_link_child(t.init, t.shell);
        drop(t.push); drop(t.young); drop(t.login);
        t.push = t.young = t.login = NULL;
        (void)say(p, "hangup off");
        spared = !ended(t.home);
        shell  = ended(t.shell) && ended(t.program);
        dies(t.shell); dies(t.program); dies(t.stray); dies(t.nobody);
        one    = reads("closing off 1\n");
        drop(t.home);
        t.home = NULL;
        none   = reads("closing off 0\n");
    }
    proc_sessions_reopen_for_test();
    tree_drop(&t);
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }

    TEST_ASSERT(shell, "its session is ended");
    TEST_ASSERT(spared, "its home's server is not");
    TEST_ASSERT(one, "and is counted as long as it lives");
    TEST_ASSERT(none, "and no longer");
}

void test_power_no_session_after(void) {
    struct tree t;
    tree_make(&t);
    struct Proc *a = proc_alloc(), *b = proc_alloc(), *c = proc_alloc();
    bool refused = false, unstamped = false, armed = false, unnamed = false;
    if (a && b && c && t.made) {
        a->pgid = b->pgid = c->pgid = 0;
        armed = apply_spawn_perms(a, SPAWN_PERM_SESSION_HANGUP);
        proc_sessions_close(SESSIONS_END_OFF);
        refused = !apply_spawn_perms(b, SPAWN_PERM_SESSION_HANGUP);
        unstamped = !(b->proc_flags & PROC_FLAG_SESSION_HANGUP);
        armed = armed && apply_spawn_perms(c, SPAWN_PERM_MAY_POST_SERVICE);
        struct Proc *late = mk(t.login, PRINCIPAL_SYSTEM);
        if (late) {
            proc_mark_may_post_service(late);
            unnamed = !proc_spawn_identity(late, USER, USER, NULL, 0) &&
                late->principal_id == PRINCIPAL_SYSTEM && !(late->proc_flags & PROC_FLAG_HOME_SERVER);
        }
        drop(late);
    }
    proc_sessions_reopen_for_test();
    tree_drop(&t);
    const bool made = a && b && c;
    struct Proc *all[3] = { a, b, c };
    for (int i = 0; i < 3; i++)
        if (all[i]) { all[i]->state = PROC_STATE_ZOMBIE; proc_free(all[i]); }

    TEST_ASSERT(made, "proc_alloc");
    TEST_ASSERT(armed, "a session before it, and any other child after it, start");
    TEST_ASSERT(refused, "a session after it does not");
    TEST_ASSERT(unstamped, "and is not marked as one");
    TEST_ASSERT(unnamed, "and no child takes a user's identity, the server of a home neither");
}

// The same through real spawns: as a user on an open machine, as a user on a closing
// one, and there with no identity asked for, as the warden starts a driver.
void test_power_no_spawn_after(void) {
    struct Proc *me = current_thread()->proc;
    int pid[3] = { 0 }, reaped[3] = { 0 }, status[3] = { -1, -1, -1 };
    for (int i = 0; i < 3; i++) {
        const bool user = i < 2;
        if (i == 1) proc_sessions_close(SESSIONS_END_OFF);
        pid[i] = sys_spawn_full_argv_identity_for_proc(me, "hello", 5, NULL, 0u, 0u, NULL, 0u,
            CAP_NONE, 0u, user, user ? USER : 0u, user ? USER : 0u, NULL, 0u, NULL);
        if (pid[i] > 0) reaped[i] = wait_pid(&status[i]);
    }
    proc_sessions_reopen_for_test();

    for (int i = 0; i < 3; i++)
        TEST_ASSERT(pid[i] > 0 && reaped[i] == pid[i], "each spawn has a child, and it is reaped");
    TEST_EXPECT_EQ(status[0], 0, "a user's program runs on an open machine");
    TEST_EXPECT_EQ(status[1], 1, "on a closing one it ends without having run");
    TEST_EXPECT_EQ(status[2], 0, "a program of the system's runs there still");
}

static bool same(const char *a, const char *b) {
    while (a && *a && *a == *b) { a++; b++; }
    return a && *a == *b;
}

// A program that is to lead a session, started both ways there are, on an open machine
// and on a closing one. There it ends before its first instruction, says of what, and
// has let its program's file go.
void test_power_no_session_starts(void) {
    struct Proc *me = current_thread()->proc;
    int pid[4] = { 0 }, reaped[4] = { 0 }, status[4] = { -1, -1, -1, -1 };
    bool said[4] = { false };
    s64 kept[4] = { 0 };
    const u32 lent = PROC_FLAG_MAY_POST_SERVICE & ~__atomic_load_n(&me->proc_flags, __ATOMIC_ACQUIRE);
    __atomic_or_fetch(&me->proc_flags, lent, __ATOMIC_RELEASE);
    for (int i = 0; i < 4; i++) {
        if (i == 2) proc_sessions_close(SESSIONS_END_OFF);
        const u64 before = spoor_total_allocated() - spoor_total_freed();
        pid[i] = (i & 1)
            ? sys_spawn_full_argv_identity_for_proc(me, "hello", 5, NULL, 0u, 0u, NULL, 0u,
                CAP_NONE, SPAWN_PERM_SESSION_HANGUP, false, 0u, 0u, NULL, 0u, NULL)
            : sys_spawn_with_perms_for_proc(me, "hello", 5, NULL, 0u, CAP_NONE, SPAWN_PERM_SESSION_HANGUP);
        struct Proc *child = pid[i] > 0 ? proc_find_by_pid(pid[i]) : NULL;
        bool dead = false;
        for (struct test_limit end = test_limit(TEST_YIELD_BUDGET_NS); child && !dead && test_limit_left(&end); ) {
            irq_state_t s = proc_table_lock_acquire();
            dead = child->state == PROC_STATE_ZOMBIE;
            said[i] = dead && same(child->exit_msg, "fail-session");
            proc_table_lock_release(s);
            if (!dead) sched();
        }
        if (pid[i] > 0) reaped[i] = wait_pid(&status[i]);
        kept[i] = (s64)(spoor_total_allocated() - spoor_total_freed() - before);
    }
    proc_sessions_reopen_for_test();
    __atomic_and_fetch(&me->proc_flags, ~lent, __ATOMIC_RELEASE);

    for (int i = 0; i < 4; i++) {
        TEST_ASSERT(pid[i] > 0 && reaped[i] == pid[i], "each spawn has a child, and it is reaped");
        TEST_EXPECT_EQ(status[i], i < 2 ? 0 : 1, "it runs on an open machine, and not on a closing one");
        TEST_ASSERT(said[i] == (i >= 2), "where it says that it got no session");
        TEST_ASSERT(i < 2 || kept[i] <= 0, "and keeps its program's file no longer");
    }
}

// The mark is set from what the thunk has stamped by then: the perms come first.
void test_power_home_is_marked(void) {
    struct Proc *me = current_thread()->proc;
    int status = -1, reaped = 0;
    // The kernel's Proc stands in for a login until the child has ended.
    const u32 lent = (PROC_FLAG_SESSION_REGISTRY | PROC_FLAG_MAY_POST_SERVICE) &
        ~__atomic_load_n(&me->proc_flags, __ATOMIC_ACQUIRE);
    __atomic_or_fetch(&me->proc_flags, lent, __ATOMIC_RELEASE);
    const int pid = sys_spawn_full_argv_identity_for_proc(me, "hello", 5, NULL, 0u, 0u, NULL, 0u,
        CAP_NONE, SPAWN_PERM_MAY_POST_SERVICE, true, USER, USER, NULL, 0u, NULL);
    struct Proc *child = pid > 0 ? proc_find_by_pid(pid) : NULL;
    bool ended_itself = false, marked = false, user = false;
    for (struct test_limit end = test_limit(TEST_YIELD_BUDGET_NS); child && !ended_itself && test_limit_left(&end); ) {
        irq_state_t s = proc_table_lock_acquire();
        ended_itself = child->state == PROC_STATE_ZOMBIE;
        marked = child->proc_flags & PROC_FLAG_HOME_SERVER;
        user   = child->principal_id == USER;
        proc_table_lock_release(s);
        if (!ended_itself) sched();
    }
    if (pid > 0) reaped = wait_pid(&status);
    __atomic_and_fetch(&me->proc_flags, ~lent, __ATOMIC_RELEASE);

    TEST_ASSERT(child && ended_itself && reaped == pid && status == 0, "a login's child ran and is reaped");
    TEST_ASSERT(user, "as the user");
    TEST_ASSERT(marked, "and was marked as the server of a home");
}

void test_power_first_end_stands(void) {
    struct tree t;
    tree_make(&t);
    struct Proc *p = proc_alloc();
    bool first = false, second = false, late = false, forced = false, spared = false;
    if (t.made && p) {
        as_driver(p);
        first  = say(p, "hangup reboot\n") == 14 && reads("closing reboot 7\n");
        // One that appeared after the first walk, as an orphan would.
        struct Proc *q = mk(t.init, USER);
        second = say(p, "hangup off") == 10 && reads("closing reboot 8\n");
        late   = q && ended(q);
        forced = t.shell->proc_flags & PROC_FLAG_EXIT_CLOSE_FORCED;
        spared = !ended(t.home) && !ended(t.login) && !ended(t.service);
        drop(q);
    }
    proc_sessions_reopen_for_test();
    tree_drop(&t);
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }

    TEST_ASSERT(first, "hangup reboot closes for a restart");
    TEST_ASSERT(second, "a second hangup is taken and does not change the end");
    TEST_ASSERT(late, "and ends what the first did not find");
    TEST_ASSERT(forced, "and forces the last close of what the first has ended");
    TEST_ASSERT(spared, "and spares whom the first spared");
}

void test_power_keeper(void) {
    struct Proc *owner = proc_alloc(), *key = proc_alloc(), *shell = proc_alloc();
    long alone = 0, kept = 0, shell_alone = 0, users_alone = 0, shell_kept = 0;
    bool untouched = false, owner_is_none = false, count = false, shell_is_none = false, users_is_none = false;
    bool speaks = false;
    const u32 n0 = power_keepers_for_test();
    power_up_for_test(1);
    if (owner && key && shell) {
        owner->caps = CAP_HOSTOWNER;
        key->caps   = shell->caps = CAP_POWER;
        owner->principal_id = key->principal_id = shell->principal_id = PRINCIPAL_SYSTEM;
        owner_is_none = !power_keeper_open(owner) && power_keepers_for_test() == n0;
        alone     = say(owner, "hangup off");
        // What an imperium gives: the right, in a program that a login started. And the right
        // in a user's program that none did.
        shell->login_sid = (u32)shell->pid;
        shell_is_none = !power_keeper_open(shell) && power_keepers_for_test() == n0;
        shell_alone   = say(shell, "hangup off");
        shell->login_sid    = 0;
        shell->principal_id = USER;
        users_is_none = !power_keeper_open(shell) && power_keepers_for_test() == n0;
        users_alone   = say(shell, "hangup off");
        untouched = proc_sessions_end() == SESSIONS_OPEN;
        count     = power_keeper_open(key) && power_keepers_for_test() == n0 + 1;
        speaks    = (key->proc_flags & PROC_FLAG_POWER_KEEPER) &&
                    !((owner->proc_flags | shell->proc_flags) & PROC_FLAG_POWER_KEEPER);
        shell->login_sid = (u32)shell->pid;
        shell_kept = say(shell, "hangup off");
        kept      = say(owner, "hangup off");
        power_keeper_close();
        count     = count && power_keepers_for_test() == n0;
    }
    const bool closed = proc_sessions_end() == SESSIONS_END_OFF;
    proc_sessions_reopen_for_test();
    power_up_for_test(-1);
    const bool made = owner && key && shell;
    if (shell) { shell->state = PROC_STATE_ZOMBIE; proc_free(shell); }
    if (owner) { owner->state = PROC_STATE_ZOMBIE; proc_free(owner); }
    if (key)   { key->state = PROC_STATE_ZOMBIE; proc_free(key); }

    TEST_ASSERT(made, "proc_alloc");
    TEST_EXPECT_EQ(n0, 0u, "nobody keeps the file before the system is up");
    TEST_ASSERT(owner_is_none, "the host owner is no keeper");
    TEST_EXPECT_EQ(alone, -(long)T_E_OPNOTSUPP, "its hangup with nobody to go on: EOPNOTSUPP");
    TEST_ASSERT(shell_is_none, "nor is a program of a session that has the right");
    TEST_EXPECT_EQ(shell_alone, -(long)T_E_OPNOTSUPP, "which would be ended with it: EOPNOTSUPP");
    TEST_ASSERT(users_is_none, "nor a user's program outside every session");
    TEST_EXPECT_EQ(users_alone, -(long)T_E_OPNOTSUPP, "which is ended too: EOPNOTSUPP");
    TEST_ASSERT(untouched, "and no session is ended for any of them");
    TEST_EXPECT_EQ(shell_kept, 10l, "with a keeper the shell's hangup is taken");
    TEST_ASSERT(count, "a holder of CAP_POWER keeps the file until it closes it");
    TEST_ASSERT(speaks, "it alone is marked as one that speaks to the person at the screen");
    TEST_ASSERT(kept == 10 && closed, "with a keeper the host owner's hangup is taken");
}

void test_power_poll(void) {
    const short all = POLLIN | POLLOUT;
    struct Rendez r = RENDEZ_INIT;
    struct poll_waiter pw;
    power_up_for_test(0);
    poll_waiter_init(&pw, &r);
    const short starting = power_poll(all, &pw);
    const bool  asleep = !pw.ready;
    power_up_for_test(1);
    power_machine_up();
    const bool  told = pw.ready;
    poll_waiter_list_unregister(&pw);
    poll_waiter_init(&pw, &r);
    const short open = power_poll(all, &pw), open_in = power_poll(POLLIN, NULL);
    const bool  asleep_again = !pw.ready;
    struct Proc *p = proc_alloc();
    if (p) { as_driver(p); (void)say(p, "hangup off"); }
    const bool  woken = pw.ready;
    poll_waiter_list_unregister(&pw);
    const short closing = power_poll(all, NULL), closing_out = power_poll(POLLOUT, NULL);
    proc_sessions_reopen_for_test();
    power_up_for_test(-1);
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }

    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_ASSERT(starting == 0 && asleep, "a starting machine: nothing is ready");
    TEST_ASSERT(told, "the end of the start wakes who waits");
    TEST_EXPECT_EQ(open, (short)POLLOUT, "an open one: writable");
    TEST_ASSERT(open_in == 0 && asleep_again, "and not readable");
    TEST_ASSERT(woken, "a hangup wakes who waits");
    TEST_EXPECT_EQ(closing, all, "a closing one: readable too");
    TEST_EXPECT_EQ(closing_out, (short)POLLOUT, "and each only for who asked");
}

void test_power_starting(void) {
    struct tree t;
    tree_make(&t);
    struct Proc *p = proc_alloc();
    g_offs = 0;
    power_firmware_for_test(fake_firmware);
    long early = 0, off = 0, late = 0;
    bool says = false, alive = false, gone = false;
    if (t.made && p) {
        as_driver(p);
        power_up_for_test(0);
        says  = reads("starting\n");
        early = say(p, "hangup off");
        alive = !ended(t.shell) && !ended(t.stray) && proc_sessions_end() == SESSIONS_OPEN;
        off   = say(p, "off");
        power_up_for_test(1);
        late  = say(p, "hangup off");
        gone  = ended(t.shell) && ended(t.stray);
    }
    const u32 offs = g_offs;
    proc_sessions_reopen_for_test();
    power_firmware_for_test(NULL);
    tree_drop(&t);
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }

    TEST_ASSERT(says, "the file says that the machine is starting");
    TEST_EXPECT_EQ(early, -(long)T_E_AGAIN, "a hangup then is EAGAIN");
    TEST_ASSERT(alive, "and ends nothing");
    TEST_ASSERT(off == -(long)T_E_OPNOTSUPP && offs == 1, "off does not ask whether it is up");
    TEST_ASSERT(late == 10 && gone, "a hangup once it is up is taken");
}

static struct Spoor *walk_to(const char *name) {
    struct Spoor *root = devctl.attach("");
    if (!root) return NULL;
    const char *names[1] = { name };
    struct Walkqid *wq = devctl.walk(root, NULL, names, 1);
    spoor_unref(root);
    if (!wq) return NULL;
    struct Spoor *leaf = wq->spoor;
    const bool hit = wq->nqid == 1;
    walkqid_free(wq);
    if (!hit) { spoor_unref(leaf); return NULL; }
    return leaf;
}

// The device's side, as the kernel's own Proc: with its CAP_POWER and without.
void test_power_file(void) {
    struct Proc *me = current_thread()->proc;
    const u64 caps = me->caps;
    g_offs = 0;
    power_firmware_for_test(fake_firmware);
    power_up_for_test(1);
    struct Spoor *f = walk_to("power"), *g = walk_to("power"), *procs = walk_to("procs");
    const bool walked = f && g && procs;
    struct t_stat st = { 0 };
    bool stat = false, refused = false, why = false, ro = false, text = false, nokeep = false;
    bool kept = false, wrote = false, passed = false, other = false, let_go = false, plain = false;
    if (walked) {
        stat = devctl.stat_native(f, &st) == 0;
        me->caps = caps & ~CAP_POWER;
        refused = !devctl.open(f, 1) && !devctl.open(f, 2);
        why     = spoor_open_errno(f) == -T_E_ACCES && spoor_open_errno(procs) == -1;
        ro      = devctl.open(f, 0) == f;
        char b[8];
        text    = devctl.read(f, b, sizeof b, 0) == 5 && b[0] == 'o' && b[4] == '\n';
        me->caps = caps;
        const bool read_open = devctl.open(f, 0) == f;
        nokeep  = read_open && power_keepers_for_test() == 0;
        kept    = devctl.open(g, 2) == g && power_keepers_for_test() == 1;
        wrote   = devctl.write(g, "off", 3, 0) == -(long)T_E_OPNOTSUPP && g_offs == 1;
        me->caps = caps & ~CAP_POWER;
        passed  = devctl.write(g, "off", 3, 0) == -(long)T_E_ACCES && g_offs == 1;
        me->caps = caps;
        other   = devctl.open(procs, 2) == procs && devctl.write(procs, "off", 3, 0) == -1 &&
                  g_offs == 1 && power_keepers_for_test() == 1;
        plain   = devctl.poll(procs, POLLIN | POLLOUT, NULL) == (POLLIN | POLLOUT) &&
                  devctl.poll(g, POLLIN | POLLOUT, NULL) == POLLOUT;
    }
    if (g) spoor_clunk(g);
    let_go = power_keepers_for_test() == 0;
    if (f) spoor_clunk(f);
    if (procs) spoor_clunk(procs);
    power_firmware_for_test(NULL);
    power_up_for_test(-1);
    me->caps = caps;
    __atomic_fetch_and(&me->proc_flags, ~PROC_FLAG_POWER_KEEPER, __ATOMIC_RELAXED);

    TEST_ASSERT(caps & CAP_POWER, "premise: the kernel's Proc holds the right");
    TEST_ASSERT(walked, "/ctl has it");
    TEST_ASSERT(stat && (st.mode & 0777u) == 0644u, "anyone reads it, its owner writes it");
    TEST_ASSERT(refused, "an open for writing without the right is refused");
    TEST_ASSERT(why, "as EACCES, which is said of no other file");
    TEST_ASSERT(ro && text, "an open for reading is not, and reads the state");
    TEST_ASSERT(nokeep, "a reader keeps nothing");
    TEST_ASSERT(kept, "a writer with CAP_POWER keeps the file");
    TEST_ASSERT(wrote, "its word is done");
    TEST_ASSERT(passed, "a word by who has only the descriptor is EACCES");
    TEST_ASSERT(other, "the other files take no word and keep nothing");
    TEST_ASSERT(plain, "the others are always ready, this one is readable when closing");
    TEST_ASSERT(let_go, "the last close lets go");
}
