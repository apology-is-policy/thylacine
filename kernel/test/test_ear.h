// An ear on a wait list: whether a step tells those that wait there. It goes off the list
// before anything is judged, since a failed assert returns and takes its stack along.
#ifndef THYLACINE_KERNEL_TEST_EAR_H
#define THYLACINE_KERNEL_TEST_EAR_H

#include <thylacine/poll.h>
#include <thylacine/rendez.h>
#include <thylacine/types.h>

struct test_ear {
    struct Rendez      r;
    struct poll_waiter pw;
};

// For a .poll that files the hook itself.
static inline struct poll_waiter *test_ear_new(struct test_ear *e) {
    rendez_init(&e->r);
    poll_waiter_init(&e->pw, &e->r);
    return &e->pw;
}

static inline void test_ear_on(struct test_ear *e, struct poll_waiter_list *l) {
    poll_waiter_list_register(l, test_ear_new(e));
}

static inline bool test_ear_off(struct test_ear *e) {
    const bool told = __atomic_load_n(&e->pw.ready, __ATOMIC_ACQUIRE);
    poll_waiter_list_unregister(&e->pw);
    return told;
}

#endif
