#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <unistd.h>
/* The library keeps no numbers of its own: the kernel is asked about this one too. */
#define HIGH 0x40000000
#define SYS_thyla_handle_flags_get 129
#define SYS_thyla_handle_flags_set 130
#define SYS_thyla_handle_dup_to 131
static long reply, asked;
static int queries, failures;
static __attribute__((unused)) long __syscall1(long number, long fd) {
    assert(number == SYS_thyla_handle_flags_get);
    ++queries; asked = fd;
    return reply;
}
static __attribute__((unused)) long __syscall3(long number, long old, long target, long flags) {
    assert(number==SYS_thyla_handle_dup_to && old==8 && target==9 && flags==0); ++queries; asked = old; return reply;
}
/* The shared header's flag setter; dup2 never sets a flag. */
static __attribute__((unused)) long __syscall2(long number, long fd, long flags) {
    (void)number; (void)fd; (void)flags; assert(0); return -1;
}
#include "descriptor-under-test.h"
#define dup2 tested_dup2
#include "dup2-under-test.c"
#undef dup2
static void check(const char *name, int old, int new, long result,
                  int want, int error, int query_count) {
    queries = 0; asked = old; reply = result; errno = EDOM;
    int got = tested_dup2(old, new);
    int ok = got == want && errno == error && queries == query_count && asked == old;
    printf("%s %s result=%d errno=%d query=%d\n", ok ? "PASS" : "FAIL", name, got, errno, queries);
    failures += !ok;
}
int main(void) {
    check("live-native", 8, 8, 0, 8, EDOM, 1);
    check("cloexec-native-preserved", 8, 8, 1, 8, EDOM, 1);
    check("absent-native", 8, 8, -EBADF, -1, EBADF, 1);
    check("negative", -1, -1, 0, -1, EBADF, 0);
    check("out-of-range-native", 1024, 1024, -EBADF, -1, EBADF, 1);
    check("legacy-kernel", 8, 8, -1, -1, ENOSYS, 1);
    check("explicit-enosys", 8, 8, -ENOSYS, -1, ENOSYS, 1);
    check("query-error", 8, 8, -EINVAL, -1, EINVAL, 1);
    check("high-number", HIGH, HIGH, 0, HIGH, EDOM, 1);
    check("high-number-absent", HIGH, HIGH, -EBADF, -1, EBADF, 1);
    check("highest-number", INT_MAX, INT_MAX, -EBADF, -1, EBADF, 1);
    check("distinct-native-target", 8, 9, 9, 9, EDOM, 1);
    printf("tests=12 failures=%d\n", failures);
    return !!failures;
}
