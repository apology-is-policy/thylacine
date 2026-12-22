// /hello-from-ramfs regression test (P4-Ia1).
//
// Loads /hello from devramfs (the cpio bound at boot via -initrd) and
// runs it via the existing exec_setup + userland_enter chain. Verifies
// the full build-from-disk pipeline:
//
//   tools/build.sh userspace  → build/usr/hello/hello (static-PIE ELF)
//   tools/build.sh kernel     → build_ramfs copies hello into build/ramfs-src
//   tools/mkcpio.py           → build/ramfs.cpio
//   tools/run-vm.sh           → QEMU -initrd
//   kernel boot               → devramfs parses cpio → g_ramfs_files
//   this test                 → test_probe_lookup("bin/hello", ...) → rfork →
//                               exec_setup → userland_enter → /hello main →
//                               t_putstr → SYS_PUTS → t_exits(0) →
//                               SYS_EXITS → wait_pid reaps
//
// If build/usr/hello/hello wasn't built (user invoked tools/build.sh
// kernel directly without going through tools/build.sh all and userspace
// hasn't been built yet — possible in fresh checkouts), the image carries
// no userspace and the test is a counted SKIP. An image that carries
// /bin/joey but not the binary is stale, and the test FAILS.
//
// Production / CI flow always goes through tools/build.sh all (or
// build_kernel which itself invokes build_userspace), so the binary
// is present and the test exercises the full path.

#include "test.h"

#include <thylacine/exec.h>
#include <thylacine/extinction.h>
#include <thylacine/proc.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../../arch/arm64/uart.h"

struct ramfs_exec_args {
    const void *blob;
    size_t      size;
};

__attribute__((noreturn))
static void ramfs_exec_thunk(void *arg) {
    struct ramfs_exec_args *ea = (struct ramfs_exec_args *)arg;
    struct Thread *t = current_thread();
    if (!t) extinction("ramfs_exec_thunk: no current_thread");
    struct Proc *p = t->proc;
    if (!p) extinction("ramfs_exec_thunk: no proc");

    u64 entry = 0, sp = 0;
    int rc = exec_setup(p, ea->blob, ea->size, &entry, &sp);
    if (rc != 0) {
        uart_puts("    exec_setup rc=");
        uart_putdec((u64)rc);
        uart_puts(" → exits(fail-exec)\n");
        exits("fail-exec");
    }

    uart_puts("    exec_setup ok entry=");
    uart_puthex64(entry);
    uart_puts(" sp=");
    uart_puthex64(sp);
    uart_puts(" → userland_enter\n");

    userland_enter(entry, sp);
}

// Shared body: load `name` from devramfs, exec it, verify clean exit.
// Returns 0 on success, -1 after failing or skipping the test.
static int run_ramfs_binary(const char *name) {
    const void *blob = NULL;
    size_t size = 0;

    // Staged into test scratch: cpio data is only 4-aligned, and the ELF
    // Ehdr cast requires 8 (UBSan -fsanitize=alignment, R5-G F61).
    int rc = test_probe_stage(name, &blob, &size);
    if (rc != 0) return -1;

    uart_puts("    /");
    uart_puts(name);
    uart_puts(" aligned=");
    uart_puthex64((u64)(uintptr_t)blob);
    uart_puts(" size=");
    uart_putdec((u64)size);
    uart_puts(" bytes\n");

    struct ramfs_exec_args args = { .blob = blob, .size = size };

    int pid = rfork(RFPROC, ramfs_exec_thunk, &args);
    if (pid <= 0) {
        test_fail("rfork failed for ramfs binary");
        return -1;
    }

    int status = -42;
    int reaped = wait_pid(&status);
    if (reaped != pid) {
        test_fail("wait_pid returned wrong pid for ramfs binary");
        return -1;
    }
    if (status != 0) {
        test_fail("ramfs binary exited non-zero");
        return -1;
    }

    uart_puts("    /");
    uart_puts(name);
    uart_puts(" reaped pid=");
    uart_putdec((u64)pid);
    uart_puts(" status=");
    uart_putdec((u64)status);
    uart_puts(" (build path verified)\n");
    return 0;
}

// /hello — C-side runtime (libt) + first hello binary (P4-Ia1).
void test_userspace_ramfs_hello(void) {
    run_ramfs_binary("bin/hello");
}

// /hello-rs — Rust nostd userspace + first Rust hello binary (P4-Ia2).
// Verifies the cargo + rust-lld + global_asm! _start path through the
// same exec_setup pipeline. Different binary, same kernel-side machinery.
void test_userspace_ramfs_hello_rs(void) {
    run_ramfs_binary("bin/hello-rs");
}
