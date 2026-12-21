// /pipe-probe regression test (P5-fd-syscalls).
//
// Pipeline:
//   tools/build.sh userspace  → build/usr/pipe-probe/pipe-probe (ELF)
//   build_ramfs                → cpio includes /pipe-probe
//   boot                       → devramfs reads cpio
//   this test                  → devramfs_lookup("bin/pipe-probe") →
//                                rfork → exec_setup → userland_enter
//                                → main → t_pipe + t_read + t_write +
//                                  t_dup + t_close + t_putstr("PASS")
//                                  + t_exits(0)
//   wait_pid                   → status = 0 → test PASS
//
// A missing /pipe-probe FAILS the test when the image carries userspace
// (bin/joey); a userspace-less image makes it a counted skip.

#include "test.h"

#include <thylacine/devramfs.h>
#include <thylacine/exec.h>
#include <thylacine/extinction.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../../arch/arm64/uart.h"

struct pipe_probe_exec_args {
    const void *blob;
    size_t      size;
};

__attribute__((noreturn))
static void pipe_probe_exec_thunk(void *arg) {
    struct pipe_probe_exec_args *ea = (struct pipe_probe_exec_args *)arg;
    struct Thread *t = current_thread();
    if (!t) extinction("pipe_probe_exec_thunk: no current_thread");
    struct Proc *p = t->proc;
    if (!p) extinction("pipe_probe_exec_thunk: no proc");

    u64 entry = 0, sp = 0;
    int rc = exec_setup(p, ea->blob, ea->size, &entry, &sp);
    if (rc != 0) {
        uart_puts("    pipe-probe exec_setup rc=");
        uart_putdec((u64)rc);
        uart_puts(" → exits(fail-exec)\n");
        exits("fail-exec");
    }

    userland_enter(entry, sp);
}

void test_pipe_probe_round_trip(void) {
    const void *staged = NULL;
    size_t size = 0;

    int rc = test_probe_stage("bin/pipe-probe", &staged, &size);
    if (rc != 0) return;
    struct pipe_probe_exec_args *args = test_scratch(sizeof *args);   // the child reads it after rfork returns
    if (!args) return;

    uart_puts("    /pipe-probe size=");
    uart_putdec((u64)size);
    uart_puts(" bytes → rfork + exec\n");

    *args = (struct pipe_probe_exec_args){
        .blob = staged, .size = size
    };

    int pid = rfork(RFPROC, pipe_probe_exec_thunk, args);
    TEST_ASSERT(pid > 0, "rfork failed for /pipe-probe");

    int status = -42;
    int reaped = wait_pid(&status);
    TEST_EXPECT_EQ(reaped, pid, "wait_pid pid mismatch");
    TEST_EXPECT_EQ(status, 0,
        "/pipe-probe exit status (0 = PASS: pipe + read/write + dup + close round-trip)");

    uart_puts("    /pipe-probe reaped pid=");
    uart_putdec((u64)pid);
    uart_puts(" status=");
    uart_putdec((u64)status);
    uart_puts(" — full byte-I/O syscall surface verified end-to-end\n");
}
