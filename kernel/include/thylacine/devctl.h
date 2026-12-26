// /ctl (devctl.c): the kernel's control and introspection files. Its Dev is
// declared with the others in dev.h; besides the in-kernel tests only
// spoor_open_errno calls into it.

#ifndef THYLACINE_DEVCTL_H
#define THYLACINE_DEVCTL_H

#include <thylacine/types.h>

struct Proc;
struct Spoor;

// Why devctl's last open of `c` was refused: -T_E_ACCES for /ctl/power, which refuses a
// writer without the right and nobody else; -1 (no cause known) for every other leaf.
s64 devctl_open_errno(const struct Spoor *c);

#ifdef KERNEL_TESTS
// The in-kernel tests' reach into devctl.c (.claude/rules/kernel-code.md,
// "Cross-file declarations"): hooks compiled only with the tests, and
// functions that are static in a production build (VISIBLE_IF_KERNEL_TESTS).
size_t devctl_format_9p_sessions_for_test(const struct Proc *reader, char *buf, size_t cap);
size_t devctl_format_procs_for_test(const struct Proc *reader, char *buf, size_t cap);
size_t devctl_format_kstack_for_test(const struct Proc *reader, char *buf, size_t cap);
size_t devctl_format_kstack_budget_for_test(char *buf, size_t cap, u32 budget_words);
u32 devctl_kstack_budget_words_for_test(void);
u32 devctl_kstack_visit_words_for_test(void);
u64 devctl_procs_snaps_held_for_test(void);   // /ctl/procs snapshots allocated, not yet freed
void devctl_procs_snap_race_for_test(void (*fn)(void *), void *arg);
bool devctl_kernel_base_readable(const struct Proc *caller);
bool devctl_system_counters_readable(const struct Proc *reader);
#endif // KERNEL_TESTS

#endif // THYLACINE_DEVCTL_H
