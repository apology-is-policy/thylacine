// /pouch-hello-cancel -- pthread_cancel ends a thread that waits (POUCH-DESIGN section 6.4,
// operator votes 227 and 233; patch 0088).
//
// The cancellation reaches the thread as the note `threadint`. Legs:
//   waits      a thread in read, nanosleep, poll, recv, sigsuspend, sem_wait, pthread_join
//              and pthread_cond_wait ends in it, with PTHREAD_CANCELED, its cleanup handler
//              run once. The handler sleeps a millisecond, which nothing may cut short: the
//              answer that ends the wait is not allowed to reach a later call. After
//              pthread_cond_wait the handler owns the mutex.
//   gap        the same, many times, cancelled at about the moment the wait begins. A note
//              taken between the library's look at the flag and the kernel's wait must end
//              that wait. Every second round SIGUSR1 comes first, and its handler reads.
//   disabled   a cancellation that is not wanted now changes nothing: the read goes on and
//              has its byte, no EINTR. The thread ends once it asks (pthread_testcancel).
//   masked     PTHREAD_CANCEL_MASKED: the wait says ECANCELED once and the thread goes on.
//   async      a thread that never calls anything ends too (PTHREAD_CANCEL_ASYNCHRONOUS).
//
// Every join has a limit, so a cancellation that is lost is this program's failure and not
// the boot's.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "pouch-census.h"

#define JOIN_S     10
#define GAP_ROUNDS 400

static int g_pipe[2], g_pair[2], g_usr[2];
static sem_t g_ready, g_never;
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static pthread_t g_other;
static volatile int g_cleaned, g_cut, g_locked, g_saw, g_errno, g_go;
static const char *g_leg = "?";

static int fail(const char *what, long v) {
    printf("pouch-hello-cancel: %s: %s (%ld)\n", g_leg, what, v);
    fflush(stdout);
    return 1;
}

static void nap_ms(long ms) {
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) != 0 && errno == EINTR) ;
}

// A cancelled thread's own calls are whole again.
static void cleanup(void *held) {
    struct timespec t = { 0, 1000000 };
    if (nanosleep(&t, NULL) != 0) g_cut = errno;
    if (held) {
        // The waiter owns the mutex again, so nobody else gets it, and it can give it back.
        g_locked = pthread_mutex_trylock(&g_mtx) == EBUSY && pthread_mutex_unlock(&g_mtx) == 0;
    }
    g_cleaned++;
}

static void in_read(void)    { char c; (void)read(g_pipe[0], &c, 1); }
static void in_sleep(void)   { struct timespec t = { 3600, 0 }; (void)nanosleep(&t, NULL); }
static void in_poll(void)    { struct pollfd p = { g_pipe[0], POLLIN, 0 }; (void)poll(&p, 1, -1); }
static void in_recv(void)    { char c; (void)recv(g_pair[0], &c, 1, 0); }
static void in_suspend(void) { sigset_t s; sigemptyset(&s); (void)sigsuspend(&s); }
static void in_sem(void)     { (void)sem_wait(&g_never); }
static void in_join(void)    { (void)pthread_join(g_other, NULL); }
static void in_cond(void)    { for (;;) (void)pthread_cond_wait(&g_cond, &g_mtx); }

static const struct { const char *name; void (*wait)(void); } WAITS[] = {
    { "read", in_read }, { "nanosleep", in_sleep }, { "poll", in_poll }, { "recv", in_recv },
    { "sigsuspend", in_suspend }, { "sem_wait", in_sem }, { "pthread_join", in_join }, { "pthread_cond_wait", in_cond },
};
#define NWAITS (sizeof WAITS / sizeof WAITS[0])

static void *waiter(void *arg) {
    size_t i = (size_t)(uintptr_t)arg;
    int cond = WAITS[i].wait == in_cond;
    if (cond) pthread_mutex_lock(&g_mtx);
    pthread_cleanup_push(cleanup, cond ? (void *)1 : NULL);
    sem_post(&g_ready);
    WAITS[i].wait();
    pthread_cleanup_pop(0);
    if (cond) pthread_mutex_unlock(&g_mtx);
    return NULL;
}

static int ended(pthread_t t, void **r) {
    struct timespec till;
    clock_gettime(CLOCK_REALTIME, &till);
    till.tv_sec += JOIN_S;
    int e = pthread_timedjoin_np(t, r, &till);
    return e ? fail("the thread did not end", e) : 0;
}

static int cancelled(pthread_t t) {
    void *r = NULL;
    if (ended(t, &r)) return 1;
    if (r != PTHREAD_CANCELED) return fail("it ended by itself", (long)(intptr_t)r);
    if (g_cleaned != 1) return fail("cleanup handlers run", g_cleaned);
    if (g_cut) return fail("the cleanup handler's sleep was cut short", g_cut);
    return 0;
}

static int start(pthread_t *t, void *(*f)(void *), size_t i) {
    g_cleaned = g_cut = g_locked = 0;
    int e = pthread_create(t, NULL, f, (void *)(uintptr_t)i);
    if (e) return fail("pthread_create", e);
    while (sem_wait(&g_ready) != 0) ;
    return 0;
}

static void *holds(void *arg) { (void)arg; for (;;) (void)sem_wait(&g_never); return NULL; }

static int leg_waits(void) {
    int e = pthread_create(&g_other, NULL, holds, NULL);
    if (e) return fail("pthread_create", e);
    for (size_t i = 0; i < NWAITS; i++) {
        pthread_t t;
        g_leg = WAITS[i].name;
        if (start(&t, waiter, i)) return 1;
        nap_ms(20);                                  // it waits by now, or the gap's leg has it
        if ((e = pthread_cancel(t)) != 0) return fail("pthread_cancel", e);
        if (cancelled(t)) return 1;
        if (WAITS[i].wait == in_cond && !g_locked) return fail("the cleanup handler did not own the mutex", 0);
    }
    return 0;
}

static void on_usr1(int sig) { char c; (void)sig; int e = errno; (void)read(g_usr[0], &c, 1); errno = e; }

static int leg_gap(void) {
    struct sigaction sa, old;
    g_leg = "gap";
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    sa.sa_flags = SA_RESTART;
    if (sigaction(SIGUSR1, &sa, &old) != 0) return fail("sigaction", errno);
    for (int n = 0; n < GAP_ROUNDS; n++) {
        pthread_t t;
        if (start(&t, waiter, (size_t)(n / 2) % 2)) return 1;      // read, nanosleep
        for (volatile int spin = n * 7 % 997; spin > 0; spin--) ;
        if (n % 2) {
            if (write(g_usr[1], "u", 1) != 1) return fail("write", errno);
            int e = pthread_kill(t, SIGUSR1);
            if (e) return fail("pthread_kill", e);
        }
        int e = pthread_cancel(t);
        if (e) return fail("pthread_cancel", e);
        if (cancelled(t)) return fail("in round", n);
        // A handler that came too late for the thread left its byte.
        struct pollfd p = { g_usr[0], POLLIN, 0 };
        char c;
        if (n % 2 && poll(&p, 1, 0) == 1) (void)read(g_usr[0], &c, 1);
    }
    return sigaction(SIGUSR1, &old, NULL) ? fail("sigaction", errno) : 0;
}

static void *disabled(void *arg) {
    char c = 0;
    (void)arg;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    pthread_cleanup_push(cleanup, NULL);
    sem_post(&g_ready);
    g_saw = (int)read(g_pipe[0], &c, 1);
    g_errno = g_saw < 0 ? errno : c;
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
    pthread_testcancel();
    pthread_cleanup_pop(0);
    return NULL;
}

static int leg_disabled(void) {
    pthread_t t;
    g_leg = "disabled";
    if (start(&t, disabled, 0)) return 1;
    nap_ms(20);
    int e = pthread_cancel(t);
    if (e) return fail("pthread_cancel", e);
    nap_ms(20);
    if (write(g_pipe[1], "d", 1) != 1) return fail("write", errno);
    if (cancelled(t)) return 1;
    return g_saw == 1 && g_errno == 'd' ? 0 : fail("the read did not go on", g_errno);
}

static void *masked(void *arg) {
    char c = 0;
    (void)arg;
    pthread_setcancelstate(PTHREAD_CANCEL_MASKED, NULL);
    sem_post(&g_ready);
    g_saw = (int)read(g_pipe[0], &c, 1);
    g_errno = g_saw < 0 ? errno : 0;
    // Told once: the next one has its byte.
    if (write(g_pipe[1], "m", 1) != 1 || read(g_pipe[0], &c, 1) != 1 || c != 'm') return NULL;
    return (void *)1;
}

static int leg_masked(void) {
    pthread_t t;
    void *r = NULL;
    g_leg = "masked";
    if (start(&t, masked, 0)) return 1;
    nap_ms(20);
    int e = pthread_cancel(t);
    if (e) return fail("pthread_cancel", e);
    if (ended(t, &r)) return 1;
    if (g_saw != -1 || g_errno != ECANCELED) return fail("the read did not say ECANCELED", g_errno);
    return r == (void *)1 ? 0 : fail("the thread did not go on", (long)(intptr_t)r);
}

static void *spins(void *arg) {
    (void)arg;
    pthread_cleanup_push(cleanup, NULL);
    sem_post(&g_ready);
    pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL);
    while (!g_go) ;
    pthread_cleanup_pop(0);
    return NULL;
}

static int leg_async(void) {
    pthread_t t;
    g_leg = "async";
    if (start(&t, spins, 0)) return 1;
    nap_ms(20);
    int e = pthread_cancel(t);
    if (e) return fail("pthread_cancel", e);
    e = cancelled(t);
    g_go = 1;
    return e;
}

int main(void) {
    g_leg = "setup";
    if (pipe(g_pipe) || pipe(g_usr) || socketpair(AF_UNIX, SOCK_STREAM, 0, g_pair) ||
        sem_init(&g_ready, 0, 0) || sem_init(&g_never, 0, 0))
        return fail("pipe, socketpair or sem_init", errno);
    if (leg_waits() || leg_gap() || leg_disabled() || leg_masked() || leg_async()) return 1;
    puts(POUCH_CENSUS_CANCEL);
    return 0;
}
