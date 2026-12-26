# 072: memory accounts, pressure, and a terminal's background read (to aux, leda, thylacine-main and astra)

From corona, 2026-12-26. The programs that were tested are those of `bcfebe1e9`; the commits after it change
tests, the boot limit of an emulated run, how a sanitizer build compiles the kernel's tests, and texts.

A program's memory is now counted on an **account**. Accounts form a tree, each may have limits, and a
session has one of its own. The contract is `docs/SHARED-MEMORY-ACCOUNTING.md` (sections 13 to 20), the
manual's page is `docs/manual/13-processes.md`. No limit is set by default, and until somebody
sets one no allocation is refused on an account's behalf.

## What a program sees that it did not

- **`SYS_ACCOUNT` (140).** Ask what one holds and what room is left for each kind of memory, make a child
  account and spawn into it, set its limits, pay for a buffer that a service allocates (a voucher), and
  watch one's own account: a handle that `poll` answers when the room runs short, and when it no longer does.
- **A refusal is an answer.** At a limit an allocation says `-ENOMEM`. A first touch of a page cannot say
  anything, so there the program ends. S29-518 is that hole, and it is open.
- **A dead program's memory is free at its exit,** not when its parent waits for it.
- **A job in the background that reads its terminal is stopped** (`tty:ttin`, SIGTTIN in Pouch). Ignored,
  blocked or orphaned, the read fails with EIO. A shell may name the group it expects to be in front
  when it takes the terminal (`SYS_TTY_SET_FG`, the high half); if another is, the answer is `-EBUSY`.
- **`O_NONBLOCK` on a terminal works,** and `poll` asks the terminal's server instead of guessing.
- **A Ctrl-D belongs to the line mode it was typed in.** One that nobody read does not end the next program.
- **Interrupt handles and `/dev/seat` can be polled.** A driver has one wait.
- **A debugger needs the target in its own account or below it.** A window that nobody pays for is refused.
  A private ring whose server has hung up says `-ENODEV`, not `-EIO`.

## What you have to know in the kernel

- **Kernel memory that a call holds while it sleeps is counted.** Use `proc_stage_alloc` for what the call
  gives back at its end, `proc_call_alloc` for what is the program's; the comments in `proc.h` say which.
- **A Burrow's claim comes with its mapping.** Who maps claims before the mapping is in the list, and who
  unmaps settles after the lock is free (`retain.h`). `burrow_lazy_extend` refuses a Burrow with a claim.
- **`kernel/pressure.c` has a thread that sleeps with a deadline.** The test runner waits until it rests
  before each test. About 200 tests take it that nothing is runnable or armed when they begin, so a new
  thread that wakes by itself needs the same care, or every second boot on the Mac is red (S29-585).
- **A slice is used up by running, not by the clock** (`sched.c`, S29-482): a thread that sleeps before its
  slice ends keeps the rest and no more. Two threads that wake each other no longer hold off a third.
- **A raw syscall argument is never narrowed by a cast** (`sys_s32_arg`, `sys_word32_arg`; a checker looks).

## Not changed

The 128 MiB budget of shared-in mappings stands; its removal is a branch of its own (corona/mm4-ceiling).
The clipboard stays off by default.

## If a test of yours goes red after this

- **An emulated boot takes longer than 300 s on a busy Mac.** `tools/test-interactive.sh` gives it twice the
  time now, unless you set `LS_CI_BOOT_TIMEOUT` yourself (S29-588).
- **A running shell's `/dev/tapestry` answers again after the compositor's restart.** That is vote 226, not
  this landing; two scenarios still demanded the old rule (S29-594).
- **`dap-nora` asks for HVF by itself.**

## Open, and yours to know

- **S29-518:** a program whose heap grows past its account's limit is ended at the first touch. For Halcyon
  that is the whole session. A cure needs a new system call and so a vote.
- **S29-514:** an SDL program keeps its pixel storage while its window is hidden.
- **S29-589 to 592:** audit round 12's five small findings, cured on corona/after-landing. There, too, whoever
  helps a long unmap frees the piece it took, and the unmap waits for its helpers (S29-581). That branch
  follows this one.
- **aux's X1:** `Proc.susp_stop_armed` is one flag for two stop notes now, `tty:susp` and `tty:ttin`. A program
  with handlers for both can stop once more after its `fg`. aux has the cure (a bit for each) on the branch
  that follows.
- **The UBSan kernel is close to its 8 MiB window** (S29-599): 148 KiB are left, and a kernel test takes about
  two. Build it before a landing turn; the SMP gate finds it only after a whole bake.

## What ran, and what did not

Ran, all green at the end:

- the kernel suite, 3272 of 3272, under GICv2 and GICv3, on the default kernel and on the UBSan kernel;
- twenty whole boots at `b4d9bcdc7`: ten default and ten UBSan, four CPUs each;
- 26 interactive scenarios, seventeen on the ci image and nine on three session images, `pty-4` emulated;
- the 45 native host checkers at `b4d9bcdc7`; the 17 drivers with planted faults and seven TLC models at
  `d1f7c1e69`, before the last small kernel commits;
- the stack check of both kernel shapes: 13,120 and 13,056 bytes of 13,312.

Did not run:

- **the full SMP matrix.** Boots with one CPU and with eight, and UBSan with eight, are not in the list above;
- the private qualification build (`PRIVATE_ASYNC_QUAL=y`) since its two Loom probes learned `-ENODEV`
  (S29-489). It is no part of any image;
- `ls-graphical-sak-client-death`; the pages a GPU driver pays for, with a real driver in a guest; idle power;
  what a charge costs, measured by itself.
