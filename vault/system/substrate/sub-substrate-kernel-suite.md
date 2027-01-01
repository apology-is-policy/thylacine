---
id: sub-substrate-kernel-suite
type: sub
parent: moc-substrate
title: "The in-kernel suite — what the boot log says, and what a reader may conclude from it"
code:
  - kernel/test/test.c
  - kernel/test/test.h
  - kernel/test/test_ear.h
audit: none
guarded-by: []
validated-by: [prose, gate-smp]
updated: 2027-01-01
---

## Purpose

`sub-substrate-gates` owns the gate's half of this story: which boot counts as a
pass, how a multi-boot run classifies a non-pass. This dossier owns the other
half -- what the kernel itself EMITS while the suite runs, in what order, and
therefore which readings of a captured serial log are sound.

Every gate in the fleet consumes that text, and so does every ad-hoc parser an
agent writes mid-investigation. It had no owning dossier, and the cost of the
gap is on the record: a parser written against a reasonable belief about the
format read 1749 of 1836 verdicts and reported a test that had FAILED as absent,
while 87 PASSING verdicts in the same green boot had been invisible to the same
pattern all along.

## Contract

What a reader of the boot log is entitled to assume:

- The number of tests is derivable from the source without booting: it is the
  number of registration rows before the table's sentinel.
- Every test that runs produces exactly one verdict -- `PASS`, `FAIL: ` with a
  message, or `SKIP` -- AFTER the line that announces its name. A `SKIP` follows
  a `[skip]` line saying what the configuration lacked.
- A verdict belongs to the most recently announced name, not to the line it sits
  on.
- The suite prints a summary tally with its own verdict word, whether it passed
  or failed. A pass reads `tests: P/T PASS`, then ` (N soft-warn)` and
  ` (K skipped)` when either is nonzero, in that order. P counts passes only, so
  on a pass P + K = T.
- Every kernel-printed line ends CRLF.

What a reader is NOT entitled to assume: that a name and its verdict share a
line; that a failing suite is cut short before its tally; that the absence of
a `[skip]` line means anything in a boot that did not pass; that the first
`  tests:` match in the log carries numbers.

## Mechanism

**The registration table is the denominator.** `g_tests[]` is the single
registration site, declared in `test.h` and defined in `test.c`. The runner
walks it until it meets a row whose function pointer is NULL -- the table ends
in an explicit sentinel -- so the test count is the number of rows before that
sentinel. Derive it; do not carry it in prose. A census that counts
registration rows and compares them with the suite's own total has two
independent routes to one number, which is the only form in which a count is
evidence.

**But counting those rows out of the log needs the conjunction of two markers,
not either one.** Measured on a green boot whose registration count is known:
the `[test] ` marker alone appears 1837 times, because the runner prints a
NON-TEST summary line (the yield-waits report) behind the same marker. The
` ... ` separator alone also appears 1837 times, because a userspace probe line
happens to contain it. Lines carrying BOTH are exactly the registration count.
Two decoys, from unrelated sources, each inflating a census by exactly one --
and off-by-one is the error least likely to be noticed, because the number still
looks right.

**A verdict is a STATE in the log, not a line in it.** The runner prints the
indented `[test] ` marker, the name, and ` ... ` BEFORE calling the test
function. The verdict is printed only after that function returns. Everything
the test emits in between lands between a name and its verdict, and three
sources routinely do:

- `test_fail` records the failure on the current test and then calls
  `sched_dump_runnable` immediately, on the failure path only -- the instrument
  that cracked a scheduler-quiescence bug, and worth its cost. So a FAILING test
  prints its name, then an all-CPU runnable dump, then `FAIL: <msg>`: three
  lines or more, never one.
- The runner itself interposes a note before the verdict when a test leaves a
  counted condition behind, such as the proc-wait timeout report.
- `test_soft_warn` prints a `[SOFT-WARN]` line, with its own newline, from
  inside the test, and does not fail it.

So a reader must track the pending name from the `[test]` marker and resolve it
on the first following verdict.

**The tally is printed by the boot, not by the harness.** `boot_main` emits the
summary; the harness only counts. The prefix `  tests:` appears TWICE in a
passing boot -- first as a bare header before the run, with no numbers after it
-- so a reader that takes the first match gets the header. The tally itself
carries its verdict word: `<passed>/<total> PASS`, with a parenthesised
soft-warn count appended when any fired, or `<passed>/<total> FAIL`. A
production build compiles no suite and prints `  tests: DISABLED` with a reason:
the same prefix, no numbers, no verdict word.

**Ledger check.** After each test, and after the sweeps and releases that follow it, which give charges back themselves (`check_accounts`), the runner prints `ACCOUNT-UNPAIRED` and reddens the test if a memory account pairing broke, then clears the count: [[sub-kernel-accounts]].

**Overrefund check.** The same for an address space's own counts: `ADDRSPACE-OVERREFUND` and a red test when one was refunded past zero, the read and the clear one exchange, so a count landing on another CPU between them is not lost ([[sub-kernel-addrspace]]). A test that refunds past zero on purpose (`resource.vma_cap`, `resource.page_charge_caps`, `addrspace.overrefund_is_counted`) asserts the count moved and first takes back exactly the counts it made (`addrspace_overrefunds_forgive_for_test`, floored), so another CPU's count still reaches the runner.

**Held lock check.** The first thing after each test: `LOCK-HELD(n)` and a red test when the suite's thread still counts `n` plain spinlocks, wake deferrals or masked interrupts (`test_locks_release`), and each goes back to what it was before the first test. An assertion returns, so a red one between a lock and its unlock leaves the lock held; every demand fault is refused from then on, and the first test that sleeps ends the boot, so the tests after it said nothing about what they test. The count does not say whose lock it was, and the lock itself stays taken: a later test that wants the same one spins. So no assertion stands between a lock and its unlock: a test calls under the lock, lets go and judges then.

**Unnamed payer check.** `ACCOUNT-UNNAMED` and a red test when a kernel thread that is not the suite's own asked for the current account, which is the root's for it, and so passed by every limit on the program it worked for: [[sub-kernel-accounts]].

**Test scratch.** `test_scratch(n)` hands a test a zeroed heap buffer, at least 16-byte aligned (a request under 16 bytes is rounded up, since kmalloc-8 objects are only 8-aligned), that the runner owns; a test may hold `TEST_SCRATCH_MAX` (8). `test_probe_stage` stages a probe binary from the ramfs into one (a ramfs file's bytes are only 4-byte aligned, and the ELF loader casts its headers), returning -1 as `test_probe_lookup` does and -2 when the binary is present but could not be staged. A probe test's exec-args struct lives in scratch too, because the child reads it after `rfork` returns, and a test that returns early would otherwise leave the child reading a dead stack frame. The runner frees a test's buffers after the stray-child sweep, and only when `wait_pid_for` answers -1, no child at all; while any child of the runner may live, the buffers are held for good and the runner prints `SCRATCH-HELD(n)`. A test's own stray is red already; a child standing since the suite began reds only the scratch witnesses, and every later test's buffers are held under its own verdict. It exists because every test static counts against the kernel image's 8 MiB window and its link-time floor ([[sub-kernel-boot-entry]]), which is why ARCH 6.2 puts test buffers on the heap. Three rows witness it: `harness.scratch_is_runner_owned` then `harness.scratch_freed_after_its_test` (adjacent: the release frees), and `harness.scratch_held_while_a_child_may_read` (the hold branch, driven directly, since a green suite never reaches it). A buffer handed to a kernel thread that outlives its test is outside the contract: such a buffer is allocated on the heap once, at its first use, and never freed, so a thread a failing test leaves parked still reads live memory. `test_fixture` (below) is the shared form. The older buffers of that shape allocate for themselves and treat a refusal as a failed premise: `dev9p`'s `wb_scratch` and Twrite capture, the back-pressure witnesses' payload and request buffers in `test_9p_srvconn_transport.c`, whose writer threads a wedged rig leaves running, and the kernel-attach write buffer in `test_devsrv_conn.c`. The 9P suites keep their largest per-test buffers in scratch as well: `spoor_transport`'s pipe pairs (each test's pair is two Spoors' `aux`), `dev9p`'s read-alignment streams (a read's destination, and the test's own copies of what it read) and `9p_client`'s bulk-write clamp (a write's payload and a read's destination). Each is reached only by calls that return before the test does, or by a Spoor the test clunks; a Spoor that a failing test leaves unclunked keeps a dangling `aux`, but nothing holds that Spoor to read through it.

**Test fixtures.** `test_fixture(slot, n)` returns a zeroed heap block, at least 16-byte aligned, that the suite keeps for the life of the kernel, as it would a static, at no cost to the image. `slot` is a `void *` the file owns. The first call allocates the block and publishes it there with a compare-and-swap, and every later call returns it; a thread that loses a race for the first call frees its own block and returns the winner's. It never returns NULL: the heap refusing a fixture is an extinction (`test_fixture: the heap refused a fixture`), since no test that shares the fixture could run. A file reaches each fixture through a one-line accessor (`fx_client()` and its kin), so whatever thread, test or registry order touches it first finds it made. A `struct p9_client` is about 43 KiB, 32 KiB of it the inline send buffer, and the suites' fake clients live this way: `9p_client`'s two, `dev9p`'s three, one each in `viv_sock`, `pipe`, `9p_srvconn_transport` and `weft_share` (the reaper's fake), and `pts`'s pair of front clients. So does `srvconn`'s poll-edge payload (64 KiB, which a writer thread sends). With those moved, and `devproc`'s 20 KiB listing buffer, `proc`'s walk chain and two ELF copies (`birth_hold`'s /hello, and `userspace_ramfs`'s, now staged by `test_probe_stage`) moved into test scratch, the UBSan objects lost 603 KiB of bss and gained 12.5 KiB of text ([[chg-2026-12-14-ubsan-headroom-fixtures]]). Seventeen further files gave up another 134 KiB the same way on 2026-12-29, when the default test kernel stood 8 KiB under its link floor as one host's compiler built it and over the floor as another's did: how near it is, is a matter of the compiler, so a link on one host does not speak for the rest. On 2026-12-31 the 8 MiB kernel had 40 KiB left on the Pi, and seventeen more buffers in thirteen files moved, the 9P transport's and fid table's first: 108 KiB there, 128 as the Mac builds it. What several tests or a thread of theirs share is a fixture (the ELF images of `exec`, `elf` and `userspace2`, `filelock`'s records, the longest poll's entries, `cons`'s and `devramfs`'s texts, `9p_client`'s sixty-four operations), what one test uses is scratch. A test that compares free pages before and after touches its fixture first. The fixtures in the `loom_*_fixture.h` and `private_pool_fixture.h` headers stay static: the host's checkers compile them too. Two adjacent rows witness it: `harness.fixture_made_once`, then `harness.fixture_outlives_its_test`, which finds the same block with its bytes intact and the runner's free count unmoved.

**Threads that a red test leaves running.** After a failed test, and when the knobs that could hold a thread are released, `test_let_threads_rest` gives the CPU away until nothing is runnable and every other CPU is idle. `sched_at_rest_for_test` answers that with every run lock held: a CPU that takes a thread out of another's tree holds its own lock until it has said that it is not idle, and between the two no tree has the thread. One that does not come to rest is left after `TEST_REST_WAIT_NS` (a second) and `TEST_REST_TURNS` (64) turns, both: a machine that stood still for the second has not given the thread its turn. An assertion returns past the lines that waited for the test's threads, and one that had not run yet did so over what the next test had set up: the tests of one file share their counters, and the wrong one was red. A thread that sleeps until a time of its own is not reached by this, so a test with such a thread ends it before it asserts (`rendez.intr_terminate_interrupts_tsleep`). A green test that leaves a runnable thread is not waited for: the next assertion that the run tree is empty names it.

**Shared state a test leaves.** A failing assertion returns from its test, past the lines that would have put back what the test changed. After every test, passed or failed, the runner puts that state back itself, prints a name for it, and reddens a test that passed and left it. The names with a release of their own suite are `P9-FIXTURE`, `PIPE-FIXTURE`, `HYPHA-FIXTURE`, `NP-FIXTURE`, `WB-REGISTRY`, `POOL-PARKED`, `LEAKED-PROC`, `STRAY-CHILD` and the test knobs (`POLL-KNOB`, `TORPOR-KNOB`, `CLOSER-KNOB`, `P9-KNOB`, `DEVSRV-POLL-HOOK`). `LOCK-HELD` comes before all of them, since the sweeps sleep. The last group runs after the threads, the Procs and the children, which may hold any of it, and is one table, `g_test_leftovers`: `KPROC-NARROWED` (an allowance on `kproc`: a narrowed Proc is refused every child, and every device outside it), `KPROC-FLAGS` (`kproc`'s flags are not those of before the first test: attached to the console, or marked as a keeper of the power file, its threads' log lines would be cut into a trusted episode, where the shipped kernel keeps them), `KPROC-HANDLE` (a handle in `kproc`'s table that was not there before the first test, closed), `HW-CLAIM` (a claim on an interrupt, a PCI function or an MMIO window, each exclusive for the boot), `WEFT-LEFT` (a share or a test binding), `WEFT-HOOK` (the weft reaper's window hook), `DEMAND-KNOB` (the page-in suite's stub Dev), `CLOCK-STEPPED` (the wall clock's offset), `IMAGE-LEFT` (an image of the exec cache still held), `PTS-LEFT` (a terminal in the registry, which has 64 places: a test that fills it and fails would refuse every later one a terminal; freed, and no hang-up posted) and `SESSION-LEFT` (a 9P session or a service connection, taken off its list). The handles go before the claims they hold, the terminals before the connections. `HW-CLAIM`, `WEFT-LEFT`, `IMAGE-LEFT` and `PTS-LEFT` take the thing from whoever has it, so they wait, unnamed, while a child that a test left lives on: it may have it. The sweep that sees that child's end releases them, and what was left meanwhile is named then and laid to no test. The window hook waits for nobody: only the runner's own thread runs it, so left set it would run in every later test's sweep. `harness.leftovers_are_put_back` leaves a narrowed `kproc`, one with other flags, a handle, claims on an interrupt and a window, a stepped clock, a weft share, a window hook, a page-in knob, a terminal, a connection and a held lock, sees each put back, and then that nothing is found a second time. An image has a witness of its own, a PCI function with an endpoint has `pci.claims_left_are_given_back`, and a terminal's binding whose watch is lost has `pts.what_a_test_leaves_is_let_go`. A weft binding of a test has none.

**A child that a test leaves.** `test_sweep_strays` reaps the runner's dead children after each test and waits up to `TEST_STRAY_WAIT_NS` for a dying one. One that is alive then is killed (`proc_test_kill_child`, the kill that a person's `kill` is, so it ends one that is stopped too), and has the same time again: a child asleep waits for something that only its test could do. Its own children come to the runner when it has ended, and each is killed once in its turn, all within `TEST_KILL_ROUNDS` times that wait. The report is `STRAY-CHILD(<n> reaped, <n> killed)`. A child that looks at no kill lives on: it is reported once (`<n> alive, pid <pid>`) and then stands, by its pid, so that no later test waits for it, and another one beside it is still seen. Its end excuses the test of that moment (`test_strays.ended`): what comes to light with it may be its own children, which come to the runner then, what waited for it, or a count that its end got wrong. Each is ended or put back, and named with `(laid to no test: a stray has ended)`; the run is red already, for the test that left the child. A knob or a handle found then still reddens its test, since those never waited. A child that was there before the first test stands from the beginning, and excuses nobody. `harness.a_child_that_stands_is_told_once`, `harness.a_child_left_waiting_is_ended` (asleep, and stopped), `harness.a_strays_own_child_is_ended_too` and `harness.a_strays_end_excuses_the_test_of_that_moment` are the witnesses of the sweep; that the runner's loop acts on its answer has none in the suite. No test waits for all of the runner's children before it starts: the runner has done that, and such a wait would last for ever behind a child that stands.

What the runner cannot put back is a test's own business: a waiter on its stack that a kernel list still names, or a helper thread in a wait. Such a test looks, lets everything go, and asserts last. The futex suite, the poll and Loom waiter tests and the terminal-ownership test are written so.

**Test threads.** `test_dying_start` runs a function on a kernel thread of a fresh Proc, for a test to kill (`test_dying_kill`) and reap (`test_dying_reap`). A slot (`struct test_dying`) has static storage, which `tools/check-test-dying-slots.py` checks at build time ([[sub-substrate-build]]): the start enters it on the runner's list, which holds `TEST_DYING_SLOTS` (64) for the boot, refusing one past that and reddening the test, and records the test that started it. The thread is freed at its last switch-out, so a test never keeps a pointer to it: `test_dying_parked`, `test_dying_view` and `test_dying_is` (whether a pointer a test holds, such as a Rendez's waiter, is that thread; the pointer is compared, never read) find it by tid under its Proc's threads lock (`harness.dying_reads_name_only_its_thread`). The start refuses a slot whose last thread was never reaped: that thread may still run, and a restart would orphan it and let its late stores land on the new run (`harness.dying_start_refuses_an_unreaped_slot`). After each test the runner clears knobs first, since a knob left set may be what holds a thread, then sweeps threads, then releases fixtures. The sweep (`test_dying_sweep`) ends and reaps every listed thread its test left unreaped: a kill, a wait of up to the soft budget, and once the thread has finished a wait of the same budget for its exit, all soft, so the test's own failure message stands. A slot a suite claims that the sweep reaps reddens its test (`THREAD-SWEPT(<test>)`), and the run goes on. A suite claims its slots in the runner's table, with a second ender and a release where it has them. The 9P client suite claims its op threads (`g_dy`, `g_dyx`, `g_dle`, `g_dle2`, `g_fw`) and marks both its shared clients device-gone, which ends every wait on the dead latch ([[sub-kernel-ninep-client]]). The blocking-pipe suite runs its consumers in three slots, hangs up the write end as its second ender, and its release (`PIPE-FIXTURE`) closes the ends a failed test left open; a stranded consumer of its signal tests leaks its ends instead. The poll, srvconn, console and tsleep suites run their blocking helpers in slots too (the pollers, the conn readers and writers, the console TX contender, the tsleep consumer), each waiting in a sleep that returns on the death of the sleeper's own Proc, so a kill ends it; they claim them with neither a second ender nor a release, because what those helpers use is their test's own (a Proc, a conn, a rendez the next test re-initialises only after the sweep) or the console's, which no later test initialises over a live one: a failed test's objects are leaked, and a helper its kill does not end is stranded. The suite's own teardown helpers leave the clients and transports up while an op thread is unreaped, and a test whose Loom ENTER thread is unreaped keeps its ring, with any buffer Burrow it installed, for the suite's release, which frees those rings first -- freeing a ring quiesces its ops in flight on a client, which a client's destroy requires -- then the clients. The sweep halts the suite in two cases: a thread still running after its kill and its suite's ender, or one that finished but whose exit never came, is stranded, and what it sleeps in can be neither freed nor re-initialised under it; and a thread no suite claims, left unreaped by its test, halts it even once the sweep has ended it, because that test skipped the teardown the thread could reach and the next test would initialise over it. A halt prints `THREAD-LEFT(<test>)`, reddens the test, still reports `PROC-WAIT-TIMEOUT` and `OFF-CPU0`, prints `SUITE-HALTED: a thread that <test> started <why>; no later test runs`, and releases no fixture after it, since each could free what the thread uses: the run ends at that test, and the `tests:` line reads `<passed>/<run> FAIL`. A test whose own thread may outlive its kill skips, while that thread is unreaped, every teardown the thread could still reach: a leak, never a free under a running thread. Only these slots are killed and reaped; a kernel test thread is listed and checked instead. Three kinds of helper stay kernel threads: one that spins or yields rather than waits, which a kill would not end (the scheduler suite's, the poll suite's await drainer); one whose test reads the Thread raw where its Proc's threads lock cannot be taken (the timer-base consumers, read inside the timer-base lock and with preemption off); and one whose test's subject is a kernel thread (the 9P closer's last close, which must never wait on a thread no kill can end).

**Kernel test threads.** A thread of `kproc` cannot be killed, so the runner lists every one a test makes instead: `test_kthread_create`, `test_kthread_create_with_arg` and `test_kthread_create_for` enter the thread on a list of `TEST_KTHREADS_MAX` (256) with the test that made it, and it leaves the list when it is freed by any path, because `thread_release` takes each kproc thread off it (`test_kthread_forget`, under the list's lock, which nests outside a CPU's run-tree lock and inside none) before the Thread can be recycled ([[sub-kernel-thread]]); a create past the bound frees the thread and reddens its test. Every kproc thread under `kernel/test` is made through these, which the same build-time checker enforces: no `thread_create_kthread_for`, and no `thread_create` or `thread_create_with_arg` whose Proc argument mentions `kproc()` or names a variable the file sets from it. A Proc pointer passed in through a parameter or a return value is past that check. `test_kthread_join_free` answers whether it saw the thread's exit and freed it, and frees nothing on an expiry; `TEST_KTHREAD_JOIN` then returns from its caller, so a test frees what its thread uses only once the join saw the exit (`harness.kthread_join_expiry_frees_nothing`). After the slot sweep comes the dev9p readiness fixture's release, which joins its own poller, a kernel thread, before it frees anything; then, when a listed thread is still running or asleep, the suites' enders (below); then the kernel-thread sweep (`test_kthread_sweep`) waits up to the soft budget for every listed thread to have exited -- committed EXITING and off its CPU, since a terminal park makes its last store, the joiner's flag, after the commit (`harness.kthread_sweep_waits_out_an_exits_last_store`) -- or never run (never dispatched: `nsched` counts a direct `thread_switch` too). One still running or asleep halts the suite as above, `<why>` naming a kernel thread, which nothing can kill (`harness.kthread_sweep_stops_at_a_sleeping_thread`), and no thread is touched. Otherwise each unrun thread comes off every run tree -- the walk takes each CPU's run-tree lock, under which a pick or a steal marks its thread `on_cpu`, so one still runnable, off every CPU and never dispatched after it can never run (`harness.kthread_sweep_takes_a_queued_thread_off_its_tree`) -- and every listed thread comes off the list unfreed, reddening its test (`KTHREAD-SWEPT(<test>)`). The walk, the second judging and the clearing hold the list's lock, which every free of a listed thread takes before it destroys it, so a failed test's rfork child still freeing its own thread frees none under them. A fixture's release may still hold such a thread and free it later, so a free here could be a second one, and a thread that can never run again is only a leak (`harness.kthread_sweep_lets_an_exited_thread_go`, `harness.kthread_sweep_lets_an_unrun_thread_go`, `harness.kthread_free_leaves_the_list`).

**A thread a test needs to stay queued.** A woken unpinned thread is placed on the waking CPU on any topology: with notify off, `select_target_cpu` returns `prev_cpu` before both the idle preference and the capacity placement (`scheduler.test_phase_placement_stays_home`, on a faked big.LITTLE topology). Notify is off in the test phase and a secondary arms no tick, but a parked peer is still no guarantee: a peer-waking test leaves it running toward its next park, and its WFI may end with no IPI, after which its idle loop picks from its own tree. Every such wake also runs a `sched()` that, finding its own tree empty, steals the first unpinned thread on another CPU's tree, whatever that CPU's IRQ mask (`scheduler.a_waking_peer_steals_only_an_unpinned_thread`). So a test that needs a queued thread to stay unrun, or to run only on its own CPU, pins it (`cpu_pinned`) and queues it on its own CPU with IRQs masked from the placement to the removal: the mask keeps this CPU from dispatching it, and the pin keeps every peer from stealing it (`scheduler.run_tree_match_is_exact`, `harness.kthread_sweep_takes_a_queued_thread_off_its_tree`; the scheduler suite makes the threads it queues on its own CPU through `sched_test_kthread`, which pins them, except where a peer taking one is the subject: `scheduler.notify_idle_peer_smoke`, `scheduler.idle_park_steals_before_parking` and `scheduler.a_waking_peer_steals_only_an_unpinned_thread` wait for that thread to exit before freeing it, and `scheduler.cpu_surplus_for_kick` repeats a try in which a peer took it or held the run-tree lock). Or it holds the peer with a pinned kernel thread spinning with IRQs masked (`ph_hold` in `test_sched.c`, used by `scheduler.ready_on_cross_cpu_enqueue`), pins the thread it queues there, and takes it off before it lets go. Tests in other suites that queue an unpinned thread on their own CPU and then read its run-tree state are not yet pinned. No test frees a thread it readied while it may still run: `thread_free` refuses one that has not exited (M87, 2026-12-14), so a test claims it off its tree first (`sched_claim_for_test`, or `test_kthread_claim_free`, which claims, then frees only a thread it can prove dead and otherwise fails the test and leaves it to the sweep) or waits for `THREAD_EXITING` itself, never for "not RUNNING". The sweep and the runner's end claim the queued, never-run threads they take off. A test that switches threads with `thread_switch` reads what it judges, frees its threads, then asserts: `nsched` counts that switch-in, so a thread left suspended in it on a red would read as running and halt the suite.

**What a wait may take.** A test waits for what has to come until `TEST_YIELD_BUDGET_NS`, 30 s, is used up, and is red then. The limit measures nothing: it ends a test whose event does not come. It is a `struct test_limit`, asked by `test_limit_left`, and the time between two looks counts for `TEST_LOOK_MAX_NS` (20 ms) at most, so a time in which the waiter's CPU stood takes no more than that off it (`harness.limit_leaves_a_stop_out`). A limit read off the counter is over at the first look behind such a time, before the thread that is waited for has had a CPU. That thread can stand as well, while the waiter looks on; for this the limit is long. The timeout of a call under test that something else has to end is `TEST_FAR_NS`, twice as long: a call that only its timeout ends is still on its way when the wait for it gives up, and a test that measures which of the two ended a call compares the time with the budget. Where the kernel itself sets a short deadline, a test of the wake sets that one far too, through a hook of its own (`cons_test_tx_room_wait_far`): a sleep looks once more when its deadline fires, so the call would go on without the wake, only later. A pause, in which nothing may happen, has its own short time. A test that lets a wait run out on purpose sets `g_test_yield_budget_ns` to `TEST_RUNS_OUT_NS` (100 ms) for that; the runner sets it back before each test.

**What the runner says of time.** The limits are far above what the waits take, so a wait that became slow would pass unseen. The runner prints `TOOK(<n> ms)` before the verdict of a test of two seconds and more. It prints `CPU0-STOOD(<n> ms)` when CPU 0 went 200 ms and more without its 1 kHz tick while the test ran: the host had it stopped, or it had interrupts masked (`harness.a_time_without_a_tick_is_seen`, [[sub-kernel-timer]]). One way the host does it is known: on a Mac that is short of memory macOS can hold a vCPU at a store for seconds, and only the QEMU of `macrunner/` gets it going again, within some tenths of a second ([[sub-mac-app-machine]]). The yield-waits line at the end counts those tests. Neither line alone makes a test red. A test that took `TEST_FAR_MS` or more is red: a call in it ended by its own timeout, and such a call can still give the right answer, for it looks once more at its end.

**What the runner says of rescued sleeps.** `RESCUED(<n> <condition>)` before the verdict counts the timed sleeps of the test that their deadline ended with the condition met, and names the condition of the last one ([[sub-kernel-rendez]]). Either a wake was lost, or its waker came just then, before the deadline or behind it, or time itself makes the condition true. The runner cannot tell these apart, so the line is no verdict. A name that nobody can account for is looked into.

**Is a wake seen?** On 2026-12-29 each call of one of the 27 functions by which this kernel wakes a sleeper was taken out, 245 of them, one to a kernel, and the suite was run without an image: 86 losses changed no result. A lost wake hides in three ways: behind a short deadline of the kernel's own; behind a second waker, a step that wakes everybody first; and behind a waiter that finds what it came for as it comes to look. So a test of a wake sets the waiter's own deadline far, lets the sleepers sleep again before the step that it is about, or puts an **ear** on the list (`struct test_ear`, `kernel/test/test_ear.h`): a hook of its own on the list that the step has to walk, which says afterwards whether it was told. A kick, `sched_kick_thread`, sends nothing while the suite runs; `sched_kick_watch_for_test` counts how often one is asked for a thread. What has no test says at the call why, except the transports that only tests use. A second list, of 114 calls that wake through a helper, ask another CPU to look or raise a flag that a wake reads, showed 52 more. Most of those that stay without a test repeat what another call says in the same step, or only ask for a look sooner than the next tick ([[sub-kernel-sched-smp]] has the kicks between CPUs); what is neither says so at the call.

**Does a call give its CPU away?** `test_beside_start`, called inside a long syscall by a thread that exits when its test is over, marks the caller as in a syscall (`in_syscall`, which its thread keeps), queues a kernel thread on its CPU, pins it there and asks for the CPU as the tick does when a slice is up. Nothing preempts a syscall and no peer may take a pinned thread, so `test_beside_ran` is true only once the caller has yielded. `test_beside_end` joins the thread and answers false if it never ran.

**A kernel thread its test left waiting.** A kill cannot end a kernel thread, so before the kernel-thread sweep judges, when a listed thread is still running or asleep, the runner calls `test_kthreads_end`. Under the list's lock it first takes every listed thread queued and never dispatched off its run tree, as the sweep would, so nothing after it can run one (a test may hold a thread that must never run, on a CPU an ender lets go); then it calls each suite's ender. The scheduler suite's (`sched_test_end_kthreads`) clears the flag its spinners spin on and sets the ones its other helpers wait for (the peer holder, the pinned blocker, waker and sleeper, whose Rendez it wakes); the timer-base and timer-wait suites' (`timerbase_test_end_kthreads`, `timerwait_test_end_kthreads`) set every consumer's condition and wake its Rendez; the smp suite's (`smp_test_end_kthreads`) gives its work-stealing workers their exit signal; the rendez suite's (`rendez_test_end_kthreads`) sets the handoff's condition and wakes its consumer. A Rendez a test never set up is zeroed, its initial state. A woken thread needs nothing more: `wakeup` places a pinned thread on its own CPU with an IPI, and, on a uniform topology, an unpinned one on the waking CPU, the runner's. The scheduler suite's yielders and the rendez handoff's consumer, which their tests free while queued, park terminally if run again rather than fall into the trampoline's halt still running, and the work-stealing workers park at their exit signal for their test to join, each on the flag of the slot it is given as its argument, so one that parks after its join gave up still parks. The attach probe's round trip closes the probe's pipe ends itself when its `rfork` fails, so its responder reads end of file and exits. Two tests whose kernel thread sleeps in a wait no ender reaches record what they observe, end the wait and join the thread before they judge: `devsrv.accept_blocks_then_wakes` tombstones its service when the connect did not wake the accepter, and `loom.wait_counts_admitting`'s control leg posts a CQE, releases the reservation and wakes the CQ waiters when the wait did not return at once. A thread no ender reaches is judged as before; the 9P closer's kernel thread still halts the suite. Witnesses: `scheduler.ender_lets_a_stranded_spinner_go`, `scheduler.end_takes_an_unrun_thread_off_before_its_enders` (on a held peer: the never-run thread is off its tree when the ender runs, and the ender alone lets the holder go and wakes the sleeper there), `scheduler.a_yielder_run_again_parks` (each of the three yielders), `timerbase.ender_wakes_a_stranded_consumer`, `timerwait.ender_wakes_a_stranded_consumer`, `smp.ender_lets_a_stranded_worker_go`, `rendez.ender_wakes_a_stranded_consumer`. The scheduler ender's legs for the pinned blocker and the waker have no witness of their own.

## Data structures

`struct test_case` (in `test.h`) is one row: the name as it appears in the log,
the test function, and then the row's own VERDICT -- a failed flag and a failure
message. Those last two are OUTPUT slots written by the harness, not
configuration: the `false, NULL` that ends every registration row is their
initial value, which is why a new test is registered by extending the array and
needs no constructor and no options. The runner holds a pointer to the row it is
currently running, and that is how `test_fail`, called from arbitrary depth
inside a test, attributes a failure without being passed anything.

(This dossier's first draft called those two fields "dispatch fields the runner
uses to decide how to invoke it". That was wrong, and it was caught by reading
the header rather than inferring from the registration rows' shape -- a comment,
or a dossier, can be true about the wrong thing.)

## Concurrency

The suite runs on one thread, in table order, in the boot's own context -- there
is no parallel test execution to reason about. Concurrency enters only as
SUBJECT: tests that start threads, and the runnable dump that `test_fail` prints
across all CPUs. Two consequences for a reader. Output from a test's own threads
can interleave with the harness's lines, which is a further reason a verdict
cannot be assumed to sit on its name's line. And the kernel's own CRLF applies
to every line regardless of which CPU printed it.

## Invariants enforced

None of the section-28 invariants is enforced here; the harness is an observer,
not a mechanism. The property it does carry is weaker but load-bearing for every
gate: **one announced name yields exactly one verdict, and the pair is ordered**
-- name first, verdict after. A parser may rely on that order and on nothing
else about adjacency.

## Error paths

`test_fail` is the only failure channel: it marks the row, stores the message of
the first failure (a helper that fails returns to a test that may go on and fail
again for it), and dumps the runnable set. A test that returns without calling it has passed,
and that is the harness's single most consequential behaviour -- see Caveats.

A failing suite is NOT cut short. The runner completes the whole table, the
summary prints the full tally with `FAIL`, and only then is `extinction` raised
with the suite's name. So a red boot carries a usable tally, and the kernel's
own failure count can be cross-checked against a reader's parse of the
individual verdicts -- two routes, one number, on the red leg as much as the
green.

## Performance

The failure-path dump costs nothing on a passing run and so cannot detune
timing-sensitive tests. The suite's cost is otherwise the sum of its tests; it
runs inside the boot, so it is on the critical path of every gate boot, which is
why a gate that only needs a verdict reads the log rather than re-running.

## Prosecution

The adversarial questions this surface deserves, each of which has been answered
wrongly here at least once:

- Does the pattern match a name and a verdict on one line? Then it is wrong
  about failures AND about a measured 87 of 1836 passing verdicts.
- Is the pattern `$`-anchored? Then it matches nothing, silently, because every
  line is CRLF.
- Does the reader report a parsed total, and does that total equal the
  registration count? A short parse is a refusal, never a verdict.
- Does an unresolved pending name exist at end of log? That is a reading
  failure, not an absent test.
- Does the reader cross-check the kernel's own tally? It is free, independent,
  and present on red legs too.
- Does the gate read the ` (K skipped)` count, or the `[skip]` lines, and treat
  a skip as NOT coverage? `tools/test.sh` does: it refuses a skip of any shape
  but the two gated ones, and a skip its own configuration does not explain
  ([[sub-substrate-gates]]).

## Seams

The log text is the seam, and it is consumed by `tools/test.sh` (the boot
verdict), by the multi-boot classifier, and by any investigation-time parser.
Only the boot banner and the `EXTINCTION:` prefix are binding tooling ABI; the
`[test]`, `[skip]`, `[SOFT-WARN]` and tally lines are prose, so a consumer
should key on their SHAPE -- including the verdict word -- rather than on a
prefix alone, and a change to any of them should be looked for in consumers
before it is made.

## Caveats

**A skip is counted and gated; it is never a pass (2026-10-22).** Until then a
test that printed `[skip]` and returned was counted as a pass, so a renamed or
unstaged binary, or a device the boot did not attach, turned a real test into a
green no-op the tally could not show. Now a test can skip only through a
helper that first proves the configuration permits the absence, and there is
deliberately no bare skip call:
- `test_image_lookup` finds a file in the ramfs that ships whenever a
  companion does. A miss FAILS when the image carries the companion -- the
  ramfs is stale -- and skips only when it carries neither.
  `test_probe_lookup` is its form for probe binaries, keyed on `bin/joey`; an
  image without userspace fails the suite anyway
  (`devramfs.live_bin_holds_the_programs`), so that skip never appears in a
  passing boot. The dlopen prover is keyed on `lib/libc.so`: an image built
  without the LLVM fork has neither. A binary too large for its buffer fails
  in every image.
- `test_paid_buffer(size)` is a DMA buffer that an account pays for, on every board: a driver's, or a surface
  where a driver's comes from the devices' own memory and costs nobody anything ([[sub-kernel-devmem]]).
  `test_paid_buffer_maps` maps it, since a surface's address is not told there. A test of who pays asks these;
  one that asked a plain buffer dropped a reference it no longer had, on the first board with such memory.
- `test_requires(present, token, nth, exact, absent)` names what a test needs
  from the machine by the bootargs word the launcher adds once per instance it
  attached ([[sub-substrate-machine]]): `thylacine.virtio-<kind>` per
  virtio-mmio device, `thylacine.virtio-pci-<kind>` per virtio PCI function,
  `thylacine.smp` for a second CPU, `thylacine.msi` for an MSI controller the
  launcher knows of. Absent and declared FAILS; absent and undeclared is a
  counted skip (vote 17); present and undeclared FAILS when `exact`, since the
  launcher attached what it did not declare -- so every green boot checks the
  declaration channel too. `msi` passes `exact` false: under KVM or hvf with
  GICv3 the launcher cannot know. `test_virtio_device` is its form for a
  virtio-mmio device. The probe each such test spawns runs only once the
  device is found, so its own missed scan is a FAIL too ([[sub-virtio-probes]]).
- `test_board_has(present, what)` is for what QEMU's `virt` machine always has
  and another board may lack: a PCI bridge, virtio-mmio slots, a clock chip.
  Absent on `virt` (the root node says `linux,dummy-virt`) it FAILS, for there
  the kernel missed it; on any other board it is a counted skip. A test whose
  numbers are `virt`'s own, or that touches an address known to be empty there,
  passes `test_on_virt()` itself. `tools/test.sh` boots `virt` alone and
  refuses such a skip like any other it does not know.
- `test_strong_entropy` asks whether a strong source seeded the CSPRNG
  ([[sub-kernel-content]]), and is a check, not a gate. Since vote 18
  (2026-10-26) the boot refuses userspace on an unseeded pool before the
  suite runs ([[sub-kernel-boot-sequence]]), so an unseeded pool here FAILS:
  a seeding bug on a CPU with RNDR, a refusal that moved on one without.
  Until then it skipped through `test_requires` on `thylacine.virtio-rng`
  on a CPU without RNDR.

The first census counted only the tests that printed `[skip]`. Audit round 1
cited twenty-five sites that returned silently instead, a census of every
early return in `kernel/test` found eight more, and round 2 found the
unconditional assertions beside them -- a test that FAILED for the same absence
a sibling skipped, and loops that passed over an empty set. Every test that
needs something a configuration can lack goes through a gate now: the
virtio-mmio rng (four tests), the PCI rng function (thirteen) or any virtio PCI
function (nine), a second PCI input function, the MSI route or controller
(four), a second CPU (eight -- the `default-smp1` rows' green no-ops), a seeded
CSPRNG (seven, through `test_strong_entropy`, a check that FAILS rather than
skips since vote 18), and the dlopen prover through
`test_image_lookup`. The census behind that sentence reads every function in
`kernel/test` that calls a configuration primitive -- the virtio and PCI
lookups and counts, the CPU counts, the DTB's MSI map and compat properties,
the GIC version, the bootargs, the ramfs lookup, the CSPRNG; a dependency
reached only through a syscall handler or a spawned probe is outside it. The
guards that could never fire (a virtio-mmio slot count, twice; an all-empty
slot page, four times) are assertions. A skip line is composed whole and
printed by one `uart_puts`, so this CPU cannot split it; `uart_puts` takes no
console lock, and the tally line is several calls, so another CPU printing at
that instant can still tear either -- which `tools/test.sh`'s reconcile turns
into a red, never a pass. The instance suffix is a terminated string even when
it is empty, so a first-instance line carries no stack bytes;
`harness.skip_line_composes_clean` composes it into a garbage-filled buffer for
the first three instances. Three tests that branch on
the CPU count or the DTB's MSI map are not skips: their other arm asserts
something real (the self-CPU path; that a host without an MSI map invents no
route), and a declared machine lacking either FAILS a sibling gate.

The initrd guards that returned silently (`devramfs_entry_count() < 1`, a
`welcome` file that would not open) are assertions now: the suite already
fails a boot without an initrd (`devramfs.initialized_with_files`), so they
were dead, and their comments said otherwise.

**This dossier covers the harness, not the tests.** `test.c` and `test.h` are
the harness. The individual test files are a separate and much larger surface --
137 files, of which 26 are claimed by the dossiers of the subsystems they
exercise and the rest are unclaimed. That gap is pre-existing and tracked with
the standing dossier backlog; nothing here closes it, and this dossier must not
be read as covering it.

## Provenance

Authored 2026-10-07 from the source, after the private-owner red legs exposed
that no dossier described the format every gate parses. The specific readings
recorded here -- the eager name print, the failure-path dump between name and
verdict, the 87 split passing verdicts, the CRLF, the tally surviving a failing
suite -- were measured against two real captured boot logs, a green one and a
mutant one, not inferred from the source alone. The skip trap predates this
dossier and is carried from the open-defect record rather than discovered here.


## October 8 private service ledger fixture

`loom.service_slots` is registered as its own ordinary suite entry and runs the
same real-module fixture as tools/test-loom-service-slots.py. Its verdict checks
bounded identity/borrow state, not private-engine activation or caller locking.
The registration increases the source-derived denominator by one. The older
50-boot 1836-test record remains historical; subsequent records must derive the
count from their exact source and observe this entry's verdict separately.


The subsequent private-owner integration adds `loom.private_slot_owner`, testing
actual page allocation, charge/refusal rollback, close with a retained borrow and
retirement refund. The denominator increases by another one; derive it from the
qualified source. This entry does not enable public service registration.


The October8 pool-owner checkpoint registers `loom.service_pool_table` as its own
ordinary test. Its shared host/guest fixture checks joint slot/member reservation,
rollback and publication, stale identity rejection, busy reap preserving both
ledgers, exact payload return and close during copyout. `loom.private_slot_owner`
adds pool-allocation refusal and exact aggregate metadata charging. These fixtures
exclude caller authority/protocol integration; a passing row does not activate
private services. The next source-specific full matrix remains pending.


October9 adds `loom.private_buffers`: an ordinary native row checking actual
registered-buffer pins, creator/image authority, partial-resolution rollback,
ring-backing refusal, provisional/live-pool replacement refusal, settled drops
after unmap, foreign-payer handling and private retirement. It does not enable
private service dispatch or certify unimplemented protocol/worker lifetimes.
The new source-specific full Mac matrix is pending.


October 9: b010ace93 passed all 50 Mac HVF boots, 1840/1840 each, including
the corrected loom.private_buffers row, pool/slot/owner rows, both D7 legs and
boot banner. Run current-gate-20261009T001717Z has 100 hash-verified raw logs
and ten pinned inputs. Default SMP1/4/8 and UBSan SMP4/8 each passed ten boots.
The earlier 3dcff4cb9 fixture-address failure remains recorded as failed; it is
not retroactively qualified. Pi/A72/KVM, guest final allocator reclamation and
absent optional graphics probes remain unqualified. Private dispatch stays off.


October 9 adds loom.private_pool_pins as an ordinary native row. It exercises
canonical registered aliases, independent backing pins, provisional overlap,
rollback identity burning, stale/busy refusal, unmap/reap/refund and close before
publication through the internal owner front-end. The denominator is now 1841;
one source-and-diff recorded SMP1 boot passed. Full matrix qualification of the
new source is pending; public service dispatch remains disabled.


October 9 adds loom.private_fixed, checking both physical-alias exclusion
directions, provisional pools, duplicate/capacity refusal, table replacement,
unmap, double release and a final fixed borrower retaining the closed owner.
The new denominator is 1842; its source-and-diff recorded SMP1 boot passed.
Protocol/worker integration and the new source's full matrix remain pending.


## October 9: native target owner witness

`loom.private_targets` raises this source's registered suite to 1843. It checks
actual native registry capture through a navigation handle, provisional rollback,
identity burn/stale refusal, busy reap, close-before-publish, fd/poster closure,
and final borrower retention/registry destruction without a peer responder.
The existing slot-owner row adds target-allocation failure/unwind and its fifth
metadata page. Default SMP1 diagnostic private-targets-diagnostic-20261009T025959Z
passed 1843/1843 plus D7 overlap, twenty distinct cycles and banner. Full Mac
matrix remains pending for the new source; prior d3563f828 50/50 had 1842 rows.
Host controls use checked doubles; no protocol, Pi or guest allocator proof is
inferred. See ASYNC-SERVICE-STATUS for hashes, harness corrections and scope.


## October 9: native target full Mac qualification

Exact source 4ac2790caa82653cf3a5bcf0f77aa5367c59535b passed all 50 Mac HVF
boots in current-gate-20261009T030505Z: default SMP1/4/8 and UBSan SMP4/8,
ten each. Every boot passed 1843/1843, including native target ownership,
private fixed/pool/buffer/owner fixtures, D7 overlap, twenty distinct d7user00..19
cycles and banner. Both gate and runner exit zero. Verification retained and
hashed 100 raw serial/harness logs and all ten captured inputs; inputs PINNED.
Minimum recorded admission free space 8786 MiB exceeds the 8192 MiB floor.
Stratum remained exact clean 61dde37; Astra's Mac lease was released. Evidence:
astra-takeover/current-gate-20261009T030505Z-result.json and run verify.py.

This is Mac qualification of internal target ownership, not complete private
async support. Continue scope/fid/request/CQ admission, usercopy/authority and
bounded protocol/worker retirement before MM0-MM4. Pi/A72/KVM, final guest
allocator reclamation and absent optional graphics probes remain unqualified.
Self-review only. No Main landing, private async/clipboard activation or removal
of the 128 MiB protection. Preserve all pinned artifact generations; current
free disk is about 8.5 GiB, so recheck admission before further heavy work.


## October 9: scope/fid reservation module witness

`loom.service_nodes` raises the suite to 1844 and invokes the same actual metadata
modules/fixture as the host sanitizer runner. It tests shared quota, provisional
child parent pins, rollback, exact identities, borrow refusal, abort versus
publication and cleanup after close. Parent protocol states are explicitly
simulated; this is no CONNECT, authority, allocator or concurrency witness.
The table is not yet owned by a runtime Loom. Diagnostic nodes-diagnostic-
20261009T035230Z passed 1844/1844 and D7 overlap/twenty cycles/banner. Full Mac
matrix is pending for this source; previous target-source50/50 had1843 rows.


## October 9: scope/fid metadata Mac gate verified

Exact source c5abd02647e9744eb200afe65e4530b19b5cd5af passed all 50 Mac HVF
boots in current-gate-20261009T035529Z: default SMP1/4/8 and UBSan SMP4/8,
ten each. Every boot passed 1844/1844, including loom.service_nodes and the
existing target/fixed/pool/buffer/owner fixtures, D7 overlap, twenty distinct
d7user00..19 cycles and banner. Gate and runner exited zero; raw verification
retained and hashed 100 serial/harness logs and all ten captured inputs. Inputs
are PINNED. Minimum recorded admission free space was 8282 MiB, above 8192.
Astra's Mac lease was released. Result: astra-takeover/
current-gate-20261009T035529Z-result.json and the run's verify.py.

This verifies metadata with explicitly simulated parent protocol states. Charged
node owner storage, actual scope/fid protocol resources, request/CQ admission,
usercopy/authority and worker retirement remain next, before MM0-MM4. Pi/A72/KVM,
final guest allocator reclamation and absent optional graphics probes remain
unqualified. Self-review only; no Main landing, private async/clipboard activation
or removal of the 128 MiB protection. Preserve pinned artifact generations.


## October 9: charged node owner and unused-node retirement

Private Loom now owns the 1536-byte SCOPE/FID metadata table in a separately
allocated, zeroed 4096-byte buddy page. Charge is reserved before allocation;
constructor failures free node/target/pool/slot storage before refunding and
dropping the exact image pin. The node allocation fault is consumed even by
early geometry refusal. Loom is 2904 bytes (native DWARF 0xb58), still one buddy
page: metadata is now six pages including slot, pool, target and node storage.
No syscall ABI or private activation changes.

At zero owner references, the retire worker has exclusive access. It cleans
unused FIDs before unused SCOPEs, using exact rollback for provisional nodes
and unused reap for live nodes; child cleanup releases its parent pin first.
Only RESERVED nodes with no own borrows qualify. READY/ADMITTED/ABORTING/RETIRED,
invalid identities and orphan payloads fail closed: actual protocol retirement
is still the engine's obligation. Node storage is freed before the final image
refund/private_end, outside locks. There is no peer I/O, wait or usercopy here.

Self-review checked whole-page charging against allocation size, all unwind
edges, last-owner exclusivity, child-before-parent ordering, stale/borrow/state
guards and final image lifetime. The native owner fixture checks node allocation
refusal, zeroed storage, complete charge, automatic provisional/live unused-scope
cleanup and restoration of image charge/refcount. Host control explicitly
simulates parent states for child cleanup; this is not a protocol witness.

Evidence: slot-owner-20261009T044245Z passes 19 controls and 18 exact ASan/UBSan
mutants, including reversed cleanup order, omitted cleanup, charge/free/unwind
and orphan guards. Initial slot-owner-20261009T043850Z passed 19 controls and
16 mutants before the two extra sensitivity checks. final-reclaim-20261009T043907Z
passes both owner-drop orders and eight omission mutants at the host allocator
boundary. Native link succeeded; node-owner-diagnostic-20261009T044103Z passed
1844/1844, D7 overlap, twenty distinct cycles and banner, source cfa1c5c63 plus
its captured diff with six stable input hashes and retained ELF/bin. Existing
lifecycle model node-owner-model-20261009T0442Z passes clean 5828 states and
seven named counterexamples. Full Mac coverage for these owner changes is
pending; prior 50/50 belongs to c5abd0264. No independent audit is claimed.

Next: actual scope/fid protocol resources and retirement, request/CQ admission,
usercopy/authority and bounded worker progress, then MM0-MM4. Private async and
clipboard stay disabled; keep the 128 MiB protection and do not land Main.
Pi/A72/KVM, final guest allocator reclamation and optional graphics remain open.

Disk admission headroom was restored by reclaiming five idle, ignored, untracked
native Cargo debug caches under the operator resource grant, from Main and old
Aux checkouts. No source, release outputs, run evidence or pinned generation was
removed. native-debug-cache-reclaim-20261009T0443Z.json inventories exact paths
and files; measured free space rose from 8164 to 8737 MiB. Full gate admission
will independently enforce the unchanged 8192 MiB floor.


## October 9: charged node owner full Mac gate verified

Exact source 262ff29d3fe306dd700481f36d1fa4dd40aaede0 passed 50/50 Mac HVF
boots in current-gate-20261009T044430Z: default SMP1/4/8 and UBSan SMP4/8, ten
each. Every boot passed 1844/1844, including charged private owner/unused-node
cleanup and existing node/target/fixed/pool/buffer fixtures, D7 overlap, twenty
distinct login cycles and banner. Both exits were zero; verified 100 raw logs
and all ten input hashes, and marked inputs PINNED. Minimum recorded admission
free space was 8208 MiB, above the unchanged 8192 floor. Mac lease released.
Result: astra-takeover/current-gate-20261009T044430Z-result.json.

This is internal owner/metadata coverage, not complete private async support.
Actual scope/fid protocol resources and retirement, request/CQ admission,
usercopy/authority and bounded worker progress remain next before MM0-MM4.
Pi/A72/KVM, final guest allocator reclamation and absent optional graphics probes
remain unqualified. Self-review only. Keep private async/clipboard disabled,
128 MiB protection and all pinned evidence; no Main landing. Current free disk
is only about 8 GiB: restore headroom before the next build/gate without lowering
admission or removing canonical evidence.

## October 9: node owner transaction fixture

The suite now contains 1845 entries. `loom.private_node_owner` creates an actual
private Loom and exercises creator/image and ABI validation, failed-copyout
rollback, stale continuation rejection, parent abort before child publication,
and close before root publication. Parent READY/ABORTING states are test
injection, not a service handshake. The fixture retains its caller reference
until cleanup, then waits for the actual private retirer before dropping the
creator. A diagnostic boot passed 1845/1845 plus D7 overlap and twenty cycles
at node-transactions-diagnostic-20261009T053938Z. This single boot does not
qualify the current source's SMP/UBSan matrix.

## October 9 06:28 UTC: scope/FID transactions full Mac gate verified

Exact source `d4825ae1e106924d67d3eb405180da7f8d5882d6` passed
`current-gate-20261009T054208Z`: 50/50 boots, default SMP1/4/8 and kernel
UBSan SMP4/8, ten each. All boots passed1845/1845 including the new
`loom.private_node_owner` fixture, D7 overlap, twenty distinct d7user00..19
login/logout cycles and the boot banner. Both gate.rc and runner.rc are0.
The verifier retained and hashed100 raw serial/harness logs and checked all ten
captured input hashes against the clean source/end-source and Stratum61dde37
provenance. Lowest recorded admission headroom16194MiB;8192MiB floor intact.
The runner released Astra's Mac lease. Result:
`astra-takeover/current-gate-20261009T054208Z-result.json`; verifier beside run.
Astra's pending files and four protected drafts, plus clean Stratum pin, were
rechecked unchanged after the run. This is self-verification, not an independent
audit. Optional graphics probes remain absent from this exact ramfs; Pi/A72/KVM
and final guest allocator reclamation remain unqualified.

This qualifies the internal reservation owner checkpoint only. Next: charged,
bounded request records and terminal-completion obligations before native
backlog publication, then actual scope/protocol binding, caller authority,
bounded progress and local retirement. Private service registration/CONNECT and
clipboard remain disabled, Main untouched,128MiB protection retained. MM0-MM4
still follow completion of async integration and its client/consumer gates.

## October 9: request ledger and actual terminal CQ fixture

The suite has1847 entries. `loom.service_requests` exercises the real bounded
request ledger with synthetic scope transitions. `loom.private_requests` owns an
actual private ring, checks request-allocation fault unwind, commits a synthetic
request result, fills the actual CQ and proves AGAIN retains the terminal. It
then latches close, corrupts user-writable CQ mirrors, advances the consumer and
verifies that private geometry posts the prior result exactly once with a
cleared receipt. Real owner retirement returns the charge. This is not a native
service handshake or proof of runtime callback retirement. The diagnostic
request-owner-diagnostic-20261009T064808Z passed1847/1847 and D7; full matrix
qualification is pending for this newer source.


## October 9: charged private protocol preparation fixture

loom.private_protocol uses actual native target admission and preallocated client
storage, with a process-tree-linked creator, both32/128KiB classes, three
allocation refusal points, image budget refusal, no backlog/byte effects,
published-owner cleanup refusal and final Loom/image retention. It exercises
unpublished construction only, not CONNECT handshake or active retirement.
Native protocol-owner-diagnostic-20261009T074413Z passes1848/1848 and D7; initial
074015Z unlinked-creator fixture failure is retained with its repair. Request
source45d26893b separately passes full50/50 at1847/1847; newer protocol source
full matrix pending. See sub-kernel-loom and ASYNC-SERVICE-STATUS for self-review.

## October 9: private CONNECT native fixture

loom.private_connect uses real registered targets, creator snapshot, native
admission and preallocated 9P version/attach progress for normal and bulk
connections. It checks allocation/expired publication rollback, duplicate
destination refusal, cancellation ordering, handshake deadlines, Rlerror phase
diagnostics, close, full CQ retention, local storage refund with a server-held
endpoint, and exact scope reap. connect-diagnostic-20261009T170730Z passes
1849/1849 plus D7 overlap/twenty cycles/banner with stable source and inputs.
Full Mac matrix pending on this source. Checked host boundary doubles separately
pass11 controls/12 named mutations; they do not constitute SMP race stress or
an independent audit. The engine is internal, handshake-only, and requires its
caller to retain entry storage. Private ring dispatch/activation stays disabled.


## October 10: private executor and operation-storage evidence boundaries

The1853 suite's loom.private_executor is qualified on exact f719ee4a3 by
current-gate-20261009T211533Z:50/50 Mac default SMP1/4/8 and UBSan4/8, D7
overlap/twenty distinct cycles in every boot. Evidence checkpoint79dfd1267
retains100 raw logs and ten input hashes. Earlier counts remain historical.

New loom.private_operation_storage raises the suite to1854 and uses real normal
and bulk READY peers to check request physical-owner retention, exact one-page
charge/refund, real allocator/quota refusal, terminal-capacity exhaustion,
identity burn and close PARKED until the owner is physically destroyed.
operation-storage-native-20261009T215931Z passes1854/1854 plus D7 overlap/twenty
cycles/banner with eleven source/six input hashes. Implementation e7ff5d1c7 is
covered only by this bounded CPU1 native run and recorded host/ARM64 checks;
prior full Mac qualification does not extend to it. General RPC/FID/buffer
dispatch and public activation remain unimplemented. Self-review only.

October10 Astra: suite remains1854 registrations. private_operation_storage
now additionally verifies actual normal/bulk root FID mapping after attach and
root metadata borrow/unused-child retention across close until physical
operation cleanup. CPU1 native fid-integration/native-20261009T221811Z passes
1854/D7/20cycles with exact source/artifact evidence. It does not test submitted
WALK/LOPEN/READ/WRITE/CLUNK RPCs or confer prior full-Mac qualification.

October10 coherent async integration adds loom.private_frontend:1855 registered
tests. New normal/bulk cases invoke the actual creator frontend and real protocol
constructor/engine adoption, verify copied correlation through native handshake,
root mapping, malformed-SQE CQ refusal and zero-submit CQ wake, then retain the
existing charged storage/close exercise. CPU1 async-integration/native-
20261010T010700Z passes1855/D7overlap/20cycles with41source/6artifact hashes stable.
Native general-operation/provided/MORE traffic and full Mac matrix remain next;
no private ABI/clipboard activation or128MiB protection change. Single-agent review.


### October 10: native general operations and provided payloads

The suite registers1856 tests after adding loom.private_native_operations. It
exercises normal/bulk native CONNECT, WALK/open DAC, fixed READ/WRITE/CLUNK,
provided leases, empty/full-CQ backpressure, independent RETURN, MORE and EOF.
The controlled peer reads actual wire requests; explicit engine visits drive
progress. This is not general-operation worker or real filesystem qualification.
Raw native-operations/provided-20261010T0210Z passes1856/1856,D7overlap/20cycles,
with41source/6artifact hashes stable. The earlier pinned-image50/50 matrix remains
qualified only at98dd4b618 (1855tests). Failed fixture build and wrong CQ flag
expectation are preserved. Single-agent self-review; no activation or128MiB change.


### Astra actual worker operation smoke verified, October 10

The native general/provided probe now runs entirely through the actual private
worker: no explicit engine visits drive it. CQ consumption uses acquire loads
and zero-submit creator kicks; physical terminal cleanup is observed under Ll.
Wake epoch and native channel occupancy observations take their owning locks.
Whole-close joins the worker before peer/mapping cleanup.

Five source-matched one-boot rows pass: default SMP1/4/8 and UBSan SMP4/8, each
1856/1856,D7overlap and20login cycles. Run native-worker/smoke-20261010T021745Z
under work/oct5-as-r9/astra-takeover. Reverified10rawlogs,41installed source hashes,
six inputs per run with cloned kernels,Stratum clean61dde37 and Astra10preserved
files. Minimum9056MiB. These smoke rows do not replace the50boot qualification
of98dd4b618. The controlled peer still leaves hostile/stalled schedules and safe
client APIs pending. Self-review is single-agent; no activation/128MiB change.

Earlier smoke021509Z stopped at8255MiB before boot completion, preserving raw
interruption evidence. Diagnostic signal handling now joins its child and saves
interrupted results. Clearing only799MiB of rebuildable Go cache restored space;
no source, saved binary or evidence was removed. Mac released after successful
smoke. Continue AS-3 native faults and owned C/Rust clients, then AS-4/MM0-MM4.


### Astra native READ faults verified, October 10

`loom.private_native_faults` adds six worker-driven READ schedules in both normal
and bulk classes after real CONNECT/WALK/LOPEN: silent peer, partial header/body,
impossible frame length, wrong reply type and full-CQ cancellation. The retained
peer endpoint and observation pin survive until local retirement. Negative CQE
identity, fixed-owner release, unregister and unchanged failed-read payload are
checked. Full CQ retains the cancellation terminal until creator acknowledgement.

Five single-boot rows pass1857/1857,D7overlap/20cycles: default1/4/8,UBSan4/8.
Run astra-takeover/native-faults/smoke-20261010T023045Z, sourcecc644dc6a plus
recorded diff62dc1a57. Ten raw logs,41sources,six inputs/row,kernel clones and
Astra10protected/pending hashes reverified; Stratum clean61dde37; minimum9221MiB.
This is bounded smoke evidence, not50boot or completed AS3 qualification.
Single-agent review records that fragment consumption before cancellation is
scheduler-dependent; next change will observe actual transport drain. Prepared
followup-write-deadline.patch is UNINSTALLED and also adds emitted WRITE abort
and READ deadline cases. No production kernel change or activation/128MiB change.
Mac released. Continue broader AS3 faults and owned clients, thenAS4/MM0-MM4.


### Astra emitted WRITE and deadline faults verified, October 10

Expanded native fault fixture to eight schedules per normal/bulk class. Canceled
WRITE is observed after its bytes reach the peer without acknowledgement; its
negative terminal and retained BYTES_SENT diagnostic do not promise remote
rollback. Silent READ expires by absolute500ms deadline and locally retires.
Partial header/body cancellation now waits for actual s2c channel drain under
the channel lock, establishing consumption before abort instead of yield counts.

Five smoke rows pass1857/1857,D7overlap/20cycles at bdba6bc5e plus diff504cd6018,
run native-faults-followup/smoke-20261010T023726Z. Reverified10rawlogs,41sources,
six inputs/row,kernel clones,Stratum clean61dde37 and Astra10preserved hashes.
Minimum9252MiB; Mac released. No50boot or completeAS3 claim. Single-agent review;
no production change, private activation or128MiB removal. Next reviewed but
UNINSTALLED native-reconnect/reconnect.patch adds1000 canceled-before-accept
attempts alternating classes with complete per-attempt ownership/accounting checks.
Broader AS3 stage/close/exec/exit/independent-media and owned clients,AS4/MM0-MM4 remain.


### Astra1000 failed native reconnects verified, October 10

One private worker/ring now survives1000failed CONNECTs before server acceptance,
alternating500normal/500bulk. Each exact canceled terminal precedes scope reap,
local parser/request/page refund and stale-identity refusal. A torn backlog peer
retains count+1 and credits+1or4; late acceptance then last-unref restores native
count/credits exactly. Retirement does not pretend peer-held storage is free.

Initial smoke024406Z failed1857/1858 because the fixture wrongly expected native
endpoint/backlog refund before late accept. RECONNECT-FIXTURE-R1 is preserved
with raw source/binary/logs; corrected assertions follow approved design section5.
No production code changed. Corrected smoke024610Z passes five rows1858/1858,
D7overlap/20cycles, default1/4/8+UBSan4/8. Source4fe965d62+diff408aed6b;
10rawlogs/41sources/sixinputs per row/kernel clones/Astra10hashes/clean61dde37
reverified, minimum9209MiB. Self-review is single-agent; no50boot or AS3 completion.

Next reviewed UNINSTALLED native-reconnect-retained/retained.patch adds a second
1000attempts with no server acceptance:32torn endpoints hold80credits and968
backlog refusals must not grow retained storage. Verify after checkpoint. Broader
AS3/owned clients,AS4/MM0-MM4 remain; no activation/Main/128MiB change. Mac released.


### Astra retained-backlog stress verified, October 10

The actual private worker now completes two 1000-attempt reconnect loops per
boot. The second accepts no peer during retries: 16 normal and 16 bulk torn
endpoints retain exactly 80 credits, while 968 backlog refusals leave retained
storage bounded. Each local scope retires/reaps; final late acceptance and last
unref restore the original native endpoint/credit counts. No production change.

Run native-reconnect-retained/smoke-20261010T025237Z passed five one-boot rows
(default 1/4/8, UBSan 4/8), 1858/1858 tests, D7 overlap and 20 login cycles each.
Source 8f31d58b9 plus diff ec849c4ad3; 10 raw logs, 41 source hashes, six inputs
per row, cloned kernels, clean external Stratum 61dde37 and Astra's ten protected
hashes reverified before documentation changes. Minimum free space 9165 MiB.
This is bounded smoke evidence, not a new 50-boot qualification or AS3 completion.

Single-agent self-review recorded. Next native-stages/stages.patch is reviewed,
UNINSTALLED and unverified: cancellation after each of six complete setup
requests, in both connection classes. Broader close/exec/exit, independent media,
owned clients, AS4 and MM0-MM4 remain. No Main/private activation/128 MiB change.


### Astra native setup-stage cancellation verified, October 10

Actual worker cancellation now passes at six complete emitted requests: VERSION,
ATTACH, pre-WALK GETATTR, WALK, pre-LOPEN GETATTR and LOPEN, in normal/bulk
classes. The peer sends no reply for the selected request; local retirement,
exact negative terminal (no successful descriptor), physical request/fixed-owner
release and unregister complete while retained peer/observation references remain.

Five one-boot rows default1/4/8 and UBSan4/8 passed1859/1859 plus D7overlap and
20login cycles each in native-stages/smoke-20261010T025901Z. Source51b95e440 plus
diff2e6e907363;10rawlogs,41installedsources,sixinputs per row and cloned kernels
reverified before docs changed. Clean61dde37 and Astra's10hashes preserved;
minimum9169MiB. Single-agent self-review; no production change or full50boot claim.

Next UNINSTALLED native-stage-close/stage-close.patch repeats those six requests
with final handle close, forced private exec cleanup and exit handle-table cleanup
(36schedules), with actual worker overlap, held references and no CQ/peer progress.
It also adds a common explicit final image-page/private-ring refund assertion.
These are production cleanup boundary witnesses; whole userspace exec/exit races,
independent media/owned clients, remaining AS3,AS4/MM0-MM4 still remain.
No Main/private activation or128MiB protection removal.


### Astra native close-boundary schedules verified, October 10

Six emitted setup requests x normal/bulk x final handle close, forced private
exec close (CLOEXEC false), and exit handle-table destruction:36 schedules now
pass with actual worker overlap. Retained observation pins force PARKED after
local transport retirement; returning them permits DONE, worker join and empty
physical request/fixed storage without CQ consumption or peer replies. The
common protocol fixture now explicitly verifies original image page_count and
zero private_rings after final retirement, before process destruction.

native-stage-close/smoke-20261010T030607Z passed five one-boot default1/4/8 and
UBSan4/8 rows,1860/1860tests,D7overlap/20cycles each. Sourcefc76769b1 plus
diffc9e5b59d77;10rawlogs/41sources/sixinputs per row/cloned kernels reverified,
clean external61dde37 and Astra10hashes preserved. Minimum9151MiB. This tests
production cleanup boundaries, not whole userspace exec/exit syscall races.
Single-agent review; no production changes, full50boot or AS3completion claim.

Next reviewed UNINSTALLED native-isolation/isolation.patch checks one byte stream
while a second scope stalls, then cancels only the latter and continues original
WRITE/provided/MORE/EOF/CLUNK with torn peer retained. Controlled native isolation
is not real media throughput. Owned clients, other AS3 integration,AS4/MM0-MM4
remain. No Main/private activation or128MiB protection removal.


### Astra same-worker scope isolation verified, October 10

One scope completes byte-checked READ while a second stalls at an observed
VERSION request. Canceling/reaping only the second preserves the first READY
transport and its WRITE/provided READ/MORE/EOF/CLUNK progress while the torn peer
remains held. Both classes pass on the same actual worker/ring. CQ4 uses existing
geometry for two CONNECT owners plus IO; full-CQ checks fill its actual capacity.

First run031230Z failed at link before any VM: a large fixture initializer emitted
unavailable memset (ISOLATION-FIXTURE-R1). Failed source/manifest/build log retained;
explicit existing byte-zero pattern fixes fixture only. Corrected run
native-isolation/smoke-20261010T031341Z passed five rows1861/1861,D7overlap/20cycles,
default1/4/8+UBSan4/8. Source5734fe538+difff3da283cc8;10rawlogs/41sources/sixinputs
per row/cloned kernels reverified before docs changed. Clean61dde37 and Astra10
hashes preserved;minimum9079MiB. Single-agent review, controlled native byte stream,
not real media throughput, whole userspace exec/exit or full50boot qualification.

Next reviewed UNINSTALLED native-midwrite/midwrite.patch injects c2s pressure
leaving5bytes, observes actual TWRITE prefix, then aborts without draining peer.
Private progress uses partial srvconn_io_nonblock, not legacy atomic frame send.
This is explicit transport pressure injection, not a valid peer transcript.
Owned C/Rust implementation source inspection is in owned-clients/; no safe-client
implementation/tests claimed. Remaining AS3/clients,AS4/MM0-MM4; no activation,
Main landing or128MiB protection removal.


### Astra partial-WRITE and client receipt ledger checkpoint, October 10

The actual private worker now emits exactly five TWRITE prefix bytes into an
explicitly pressure-filled channel, then aborts locally without peer drain.
Both classes verify exact negative terminal/BYTES_SENT, fixed-owner release and
unregister while peer/observation references remain. This is transport pressure
injection, not a valid peer transcript. Nine IO fault schedules per class.

native-midwrite/smoke-20261010T032012Z passed five one-boot rows1861/1861,
D7overlap/20cycles, default1/4/8+UBSan4/8. Source00f4d736d+diff106e399f2e;
10rawlogs,41sources,sixinputs/row,kernel clones and Astra10hashes reverified,
clean external61dde37; minimum9148MiB. Bounded smoke, not50boot or AS3completion.

Uninstalled C/Rust receipt-ledger foundations validate bounded geometry, exact
receipts and ring-local identity, stale/double/out-of-order returns and failed
RETURN retention. Earlier leases survive final/EOF. Self-review LEDGER-REVIEW-R1
added a distinct library owner identity to prevent matching tuples across rings
from returning foreign leases. Host ledger-20261010T032905Z passed Rust six cases
at opt0/opt2 and LLVM22 C ASan+UBSan; all12mutants compiled then failed assertions.
Eight source hashes and32command/rawlog records reverified. Initial Apple ASan
run032712Z stalled before main; HOST-ASAN-R1 sample shows reentrant ASan startup
spinlock. Failure evidence preserved; that C run is not a pass.

These are metadata foundations only, without owned backing, payload borrows,
paired CQ reap, futures, retirement or native safe-client qualification. Continue
owned C/Rust lifetimes then remaining AS3/AS4/MM0-MM4. Single-agent self-review;
no independent audit, Main landing, private activation or128MiB protection change.


### Astra paired completion-reader foundations, October 10

Uninstalled C/Rust paired readers now acquire CQ tail, copy the CQE and matching
receipt, then release head exactly once. Geometry validates aligned disjoint
header/CQE/receipt regions and bounded power-of-two entries; corrupt occupancy
or a second head writer refuses without acknowledgement. Returned records own
copies and survive slot reuse; this does not return or expose a payload.

owned-clients/paired-20261010T033551Z passed Rust four scenarios at opt0/opt2,
LLVM22 C ASan+UBSan, and100000 concurrent records per run across counter wrap.
All six receipt-index/double-ack/overlap mutants compiled then failed assertions.
Nine source hashes and20command/rawlogs reverified. Single-agent review records
unsafe mapping/producer contracts and C no-alias/exclusive-reader obligations;
concurrent stress is not a memory-model proof. Astra's10pending/protected hashes
and exact clean external61dde37 preserved. Mac released; disk remains above8GiB.

These helpers remain uninstalled and require owned mapping/backing, read-only
PayloadLease, future cancellation and bounded failed-return/client retirement.
No native safe-client qualification or complete AS3 claim. Continue those client
lifetimes before remaining AS3/AS4/MM0-MM4; no Main, activation or128MiB change.


### Astra owned payload lifetime cores, October 10

Uninstalled Rust/C cores consume backing and retain it independently of CQ and
client lifetimes. Read-only leases keep storage alive; explicit RETURN errors
preserve exact ownership/errno. Drop/abandon uses one pre-reserved pending cell
per member, with at most64retry attempts per progress call. Earlier A bytes survive
B return and final/EOF. Removing the retirement record requires client closing,
zero live leases and confirmed local retirement; controller destruction closes
once while existing leases retain backing. Native pins remain a backend contract.

Rust payload-20261010T034518Z passed six scenarios at opt0/opt2, four compile-fail
checks (borrowed return, mutable view, moved storage, legacy reap), valid-return
control and four runtime mutants. Initial034434Z negative fixture failed: wildcard
let _ did not access moved storage (PAYLOAD-FIXTURE-R1); evidence preserved, actual
field access now rejects E0382. C payload-c-20261010T034735Z passed six scenarios
under LLVM22 ASan+UBSan and optimized NDEBUG core objects plus four runtime mutants.
Five/seven source hashes and19/17raw command records respectively reverified.

Single-agent review derived lengths from owned backend rather than caller claims
(PAYLOAD-REVIEW-R1), and moved C state mutations outside assertions before release
controls (R2). Astra10hashes and clean external61dde37 preserved; disk9153MiB.
These are one-pool components with simulated backends, not native complete clients:
one shared full-ring controller, global64-member/cross-pool exclusion, syscall/
paired-CQ integration, fixed I/O ownership, futures and bounded executor retirement
still remain. Do not give each native pool independent whole-ring close authority.
Remaining AS3/AS4/MM0-MM4 pending; no Main, activation or128MiB protection change.


### Astra shared full-ring payload owners, October 10

Uninstalled C/Rust ring_payload cores replace independent one-pool retirement for
intended integration. One backend retains all backing and whole-ring authority;
pool drop closes only that pool. Other pools and live payloads keep their bytes.
All pools share64member admission and cross-pool overlap exclusions. Failed/busy
pool destroy retains slots/ranges/capacity; only zero permits reuse with a newer
full incarnation. Pending/lease cells total at most64, allocated at admission;
progress makes at most64RETURN and64destroy attempts without allocating.

Rust ring-payload-20261010T035754Z passes seven scenarios at opt0/opt2, four
compile-fail contracts plus positive control, and six runtime mutants. C
ring-payload-c-20261010T035801Z passes seven scenarios under LLVM22 ASan+UBSan
and optimized NDEBUG core plus six runtime mutants. Five/seven source hashes
and23/21raw command records respectively reverified. Earlier six-case runs
035413Z/035628Z retained and verified before adding explicit-return/EOF coverage.
Astra10hashes and clean external61dde37 preserved; disk9131MiB, Mac released.

Single-agent review records that separate pools need not mean independent scopes.
Native adapter still must pre-reserve local metadata before kernel registration,
retain failed commit cleanup, authenticate paired CQ/request identities, and bind
owned mapping/storage, fixed I/O, futures and executor retirement. Current unsafe
attach accepts only adapter-proven native pool identities; simulated backend tests
do not qualify that missing boundary. Remaining AS3/AS4/MM0-MM4 pending; no Main,
private activation,128MiB change or independent audit claim.


### Astra pool registration transactions, October 10

Uninstalled C/Rust shared-ring cores now prepare all ownership metadata and
precharge the global64-member bound before registration. Successful publication
binds the actual full pool identity without allocation. Confirmed negative+zero
output rollback refunds admission and preserves errno; uncertain, malformed,
stale or colliding results retain a quarantined reservation and close the whole
owner while existing leases keep their bytes. No destroy uses an untrusted ID.
Ledger bind is one-time even after all leases return. Native adapter must prove
that negative+zero output means no surviving registration/pins; this is currently
a trusted simulated-backend contract, not verified public syscall behavior.

registration-20261010T040736Z:13Rust cases opt0/opt2,4compile-fail+positivecontrol,
10runtime mutants. registration-c-20261010T040751Z:14C cases LLVM22ASan+UBSan and
optimized NDEBUG core,10runtime mutants. Five/seven source hashes and31/29raw
command records reverified; no late allocation on observed registration paths,
C allocation failure before native admission verified. REGISTRATION-REVIEW-R1
rejects guessed cleanup of malformed/colliding IDs; single-agent self-review in
owned-clients/registration-self-review.txt. Astra10hashes and clean61dde37 intact.
Native mapping/backing/syscall adapter, paired CQ/request correlation, fixed I/O,
futures and executor retirement remain; AS3/AS4/MM0-MM4 still pending. No Main,
private activation,128MiB change, independent audit or native-client pass claim.


### Astra request/CQ correlation, October 10

Uninstalled C/Rust request tables preallocate at existing CQ capacity (<=8192).
Library-wide monotone cookies reject cross-ring/stale completions; exact pool,
flags, receipt and length checks precede state changes. Prepared rollback ends at
SQ publication; ENTER errors never authorize storage reuse. MORE remains active,
terminal records stay charged until consumption, and payload receipts travel only
with delivery, independently of terminal metadata. Abandon requests scope-wide
abort once per request and retains ownership until terminal/retirement; actual
executor and storage owners remain to be integrated.

request-book-20261010T062909Z passed seven cases per language, Rustopt0/opt2,
Clone/Send compile failures with positive control, C LLVM22ASan+UBSan and optimized
NDEBUG core, and12runtime mutants. Ten source hashes/40raw commands reverified.
REQUEST-BUILD-R1 initial041455Z C build refused misleading indentation; preserved
failure, corrected loop formatting, no initial C runtime pass. Single-agent review
in owned-clients/request-self-review.txt records CQ-only terminal retention and
remaining native ownership boundary. Astra10hashes and cleanexternal61dde37 intact;
disk10041MiB before run,Mac released. No complete safe-client/AS3 claim, private
activation,Main,128MiB change or independent audit. AS4/MM0-MM4 still pending.


### Astra composed CQ/request/payload checks, October 10

Actual C/Rust paired reader, request book and shared pool lease cores now run
together in two host scenarios per language. CQ acknowledgment/reuse and final
consumption preserve held A while B returns; wrapper/CQ destruction leaves A's
owned backing intact. Abandoned MORE with failed return remains pending; malformed
pool identity is rejected after paired copy and explicit owner close retains A.
Producer, backing and retirement confirmation are simulated; no actual native
syscall, scope ABORT, fixed-I/O or future/executor qualification is implied.

composed-ring-20261010T063524Z passed Rustopt0/2, C LLVM22ASan+UBSan/NDEBUG and six
runtime mutants. Nineteen source hashes/30raw commands reverified. Initial063431Z
clean cases passed but mutant runner demanded FAILED summary when deliberately
missing live-count accounting caused an underflow/abort; COMPOSED-HARNESS-R1 raw
logs retained and exact expected diagnostic corrected. No full initial-suite pass.
Single-agent composed-self-review.txt records boundaries. Astra10hashes and clean
external61dde37 preserved; Mac released. Native owned mapping/backing/control and
composed controller/fixed-I/O/futures/executor remain, then AS3/AS4/MM0-MM4 gates.
No Main, private activation,128MiB protection change or independent audit claim.


### Astra owned mapping boundary, October 10

Uninstalled C/Rust owners now consume the mapping backend and validate the full
88-byte setup geometry before pointer access: header/SQ index/SQE/CQE/receipt
regions, exact counts/sizes, alignment, overlap, overflow and original mapping
identity. Fresh header checks precede exclusive paired-reader construction.
Failures close/destroy the original owner once; successful close is idempotent
and prevents further CQ access. No raw mapping/descriptor or clone API escapes.
Actual native setup/control/SQ publication and kernel pin retirement remain
trusted backend obligations, not a completed native adapter or AS3 qualification.

owned-mapping-20261010T064503Z passes Rust5 cases opt0/2,C6 scenarios LLVM22
ASan+UBSan/NDEBUG,3 ownership compile failures plus control,10 runtime mutants.
Eleven source hashes/snapshots and38raw command logs reverified before docs.
MAPPING-HARNESS-R1 initial064425Z clean profiles passed but custom case3 panic
missed runner's expected literal diagnostic; preserved evidence, fixed expected
Rust FAILED summary, full retry passed. Single-agent mapping-self-review.txt
records pointer/lifetime/cleanup review and remaining unsafe backend boundary.
Astra10hashes and cleanexternal61dde37 preserved; Mac released. Native adapter,
SQ publisher, composed controller/fixed-I/O/futures/executor remain before AS3,
AS4 and MM0-MM4. No Main, private activation or128MiB protection change.


### Operator-directed parking of SQ reuse correction, October 10

SQ-REUSE-R1 found shared sq_head publication before SQ-index/SQE copying; a
producer can reuse storage before the kernel snapshot. Proposed correction and
regression are preserved, unapplied, in astra-takeover/native-sq-reuse/sq-reuse.patch
with exact base, full patched source and PARKED.md. Operator reported a classifier
block and requested parking for Corona. No rejection reason was visible to this
turn; no bypass or assumption of future clearance is authorized. Only the four
agent-authored kernel changes were restored after complete patch preservation.

Already-launched native065006Z completed: five one-boot default1/4/8,UBSan4/8 rows,
1862tests each, D7overlap/20logins, min9944MiB. Raw source/diff/input/kernel/log
hashes reverified before restoring source. Host065053Z exact copy/release block
passed sanitizer/optimized profiles; old-order mutant failed cookie assertion.
Tests qualify only the parked patched source. Current build kernels include that
patch and MUST NOT be treated as matching the restored checkout. No full50boot,
complete AS3 or independent audit claim. Astra10hashes/cleanexternal61dde37 intact.

Continue independent fixed-I/O ownership, cancellation bookkeeping and bounded
executor retirement with simulated backends. Native SQ submission/integration
and complete async qualification depend on resolving the parked item. Async-first
then MM0-MM4 order and all activation/128MiB/Main gates remain. Heartbeat prompt
updated with exception; its existing PAUSED status preserved.


### Astra independent fixed-I/O ownership, October 10

Uninstalled Rust/C fixed operations now share the existing ring backing owner.
Checked reservations exclude provided pools in both directions, permit WRITE
copy-in only before publication, and expose READ bytes only after a validated
terminal result. Active drop requests scope cancellation while retaining storage;
failed ENTER has no rollback path. Confirmed terminal or whole-owner retirement
reclaims abandoned reservations. Live terminal views retain backing past wrapper
close. One preallocated reservation per registered buffer (<=64) is a conservative
library limit; actual request accounting still requires RequestBook integration.

Rust fixed-io074052Z:20cases opt0/2,6compile-fail+control,8mutants. C fixed-io-c074317Z:
21scenarios LLVM22ASan+UBSan/NDEBUG,8mutants. Composition074349Z:two scenarios per
language, bothprofiles,6mutants. Five/seven/nineteen source hashes and29/25/30raw
commands/snapshots reverified; single-agent fixed-self-review.txt records lifetime,
callback, aliasing, cancellation and release checks. All backends, terminal and
retirement proofs are simulated; typed futures/native request integration and
bounded executor retirement remain. WRITE cancellation never implies remote rollback.
Astra10hashes/cleanexternal61dde37 preserved. SQ reuse remains parked and unapplied;
no native gates rerun, Main landing, private activation or128MiB change. Heartbeat
remains paused as found. AS3/AS4/MM0-MM4 remain incomplete.


### Astra typed fixed request controllers, October 10

Uninstalled C/Rust controllers couple preallocated request metadata and fixed
storage through exact library cookies. Preparation failures release both
reservations; active abandonment requests scope abort once and retains ownership
until authenticated terminal or whole-owner retirement. READ results own backing
past driver close; WRITE results preserve actual errors. Malformed/foreign records
close only the affected driver. No allocation in receive/completion/drop/progress.
TYPED-REVIEW-R1 fixes prepared/active polling after driver drop to report Closing
while retaining storage, rather than waiting indefinitely without a driver.

Rust083816Z:10cases opt0/2,4compile-fail+control,6mutants,8hashes/23commands.
C083803Z:11scenarios LLVM22ASan+UBSan/NDEBUG,6mutants,13hashes/25commands.
Raw logs/source snapshots and current diff reverified before documentation;
initial nine-case Rust083141Z retained. Single-agent typed-self-review.txt records
ownership/error/retirement boundaries. Protected10/cleanexternal61dde37 and parked
kernel base preserved. These are typed polling handles, not Future/waker/executor
or native SQ integration. Continue bounded executor retirement/futures independently;
SQ correction remains parked/unapplied. Heartbeat resumed ACTIVE under operator's
latest autonomous-continuation instruction. AS3/AS4/MM0-MM4 remain incomplete;
no Main, private activation or128MiB protection change.


### Astra bounded library retirement owners, October 10

Uninstalled C/Rust executors reserve a bounded retirement cell before the driver
factory runs. Dropping a managed client transfers it to its existing cell without
allocation; confirmed local retirement and ended storage users are required before
reuse. A rotating progress round visits at most min(budget,capacity) cells, keeping
busy entries charged while allowing later ones to finish. Root shutdown closes
descriptors once, rejects new operations and preserves existing payload backing.
The1..64cell bound is conservative library configuration, not a new kernel quota.

Eight scenarios/language pass: Rust084435Z opt0/2,2compile-fail+control,6mutants;
C084418Z LLVM22ASan+UBSan/NDEBUG,6mutants. Nine/fifteen source hashes and21/27raw
command records reverified. Initial084249Z Rust clean profiles passed; final
mutant failed correctly with unreachable-factory panic, but diagnostic expected
assertion. RETIREMENT-HARNESS-R1 evidence retained, expected diagnostic corrected,
complete retry passes. Single-agent retirement-self-review.txt records ownership,
allocation, shutdown and fair bounded progression. Protected10/cleanexternal61dde37
and parked kernel base unchanged. Event-loop wakeups/typed Future integration and
native backend remain pending; this is not a full async executor/AS3 pass. SQ stays
parked/unapplied. Heartbeat ACTIVE; AS4/MM0-MM4 and all activation guards remain.


### Astra Rust fixed Futures and bounded wake registrations, October 10

Uninstalled Read/Write Futures own typed requests and reserve one of64wake cells.
Preparation errors roll back registration; Future drop unregisters without
releasing active storage. Terminal delivery wakes a bounded snapshot; polling
rechecks readiness and READ results retain backing. Waker clone precedes readiness
check, replacement precedes old-Waker drop, and clone/drop/wake callbacks execute
outside internal borrows. Root close wakes unfinished tasks while preserving
owned storage. No internal allocation on observed Arc-waker poll/receive paths;
arbitrary caller Waker implementations can allocate and are outside that claim.

fixed-futures085203Z:12cases opt0/2,2compile-fail+control,6mutants;9hashes/21raw
commands verified. Eleven-case085056Z pass retained before full64cell regression.
FUTURE-REVIEW-R1 records reentrant clone/drop/wake checks and lost-wakeup mutants.
Single-agent futures-self-review.txt; protected10/cleanexternal61dde37 and parked
kernel base unchanged. Integration with the bounded retirement owner is next:
notifications must escape every enclosing manager borrow before invocation.
Native event/sleep/deadline integration remains pending; no complete async executor,
AS3 or C callback qualification is claimed. SQ stays parked; heartbeat ACTIVE,
AS4/MM0-MM4 and all Main/private-activation/128MiB guards remain.


### Astra Future/retirement ownership composition, October 10

One generic Rust retirement queue now supports polling and Future drivers with
preallocated cells. Completion, client drop and executor shutdown return deferred
wake batches, dispatched after all enclosing borrows end. Progress detaches ready
entries before driver destruction. Callback tests poll tasks and drop/access peer
clients safely. Normal client retirement preserves an already-terminal WRITE
success; held READ results still block cell reuse until their users finish.

Composition090037Z:6cases opt0/2,2compile-fail+control,6mutants,10hashes/21commands.
Polling retirement regression090048Z:8cases,2compile-fail+control,6mutants,
10hashes/21commands. Future regression090111Z:12cases,2compile-fail+control,
6mutants,9hashes/21commands. Raw source/diff/logs reverified. Initial090001Z clean
profiles passed; borrow mutant aborted during destructor cleanup after exact
RefCell panic, so expected FAILED footer was absent. FUTURE-RETIRE-HARNESS-R1
preserves failure and corrects expected diagnostic; complete retry passes.

Single-agent future-retirement-self-review.txt records composition and remaining
local-progress duty. Local event/sleep/deadline integration is next, including
notification when the last held result drops; callers currently drive progress
explicitly. C unchanged. Protected10/cleanexternal61dde37 and parked kernel base
preserved. No native SQ or full AS3 qualification; heartbeat ACTIVE, AS4/MM0-MM4
and Main/private-activation/128MiB guards remain.


### Astra creator-local retirement progress, October 10

The uninstalled Rust owner now signals a coalesced creator-thread pulse when a
request/result or payload releases ownership, a pool/client retires, or a fixed
terminal completion arrives. The bounded retirement queue consumes each pulse
as one rotating sweep; zero and partial budgets preserve pending work. Busy
entries become quiet until another event, avoiding an idle retry loop. A held
READ result can release the last local owner and enable retirement without a
new CQ. Existing retirement proof and storage-lifetime requirements still apply.

Local-progress091022Z:7cases opt0/2,2compile-fail+control,6mutants. Composition
regression091254Z:6cases; polling retirement091311Z:8cases, each opt0/2 with
2compile-fail+control and6mutants. Each run has10source hashes/21commands;
source/snapshot/HEAD/diff and raw diagnostics verified before documentation.
Single-agent local-progress-self-review.txt records event coalescing, bounded
sweeps, lifetime and callback checks. No new test/harness failure. C unchanged.

Next is local event-loop/sleep/deadline integration with simulated events.
This pulse performs no OS wake and is creator-thread only. Callers still invoke
progress_notified and check needs_progress before sleep; backend readiness and
retirement changes need explicit notification. No native or full AS3 gate is
claimed. Protected10/cleanexternal61dde37 and parked kernel base preserved.
SQ stays parked/unapplied; AS4/MM0-MM4, Main/private activation and128MiB guards
remain. Heartbeat ACTIVE under continuing operator authorization.


### Astra simulated local wait/deadline coordination, October 10

The uninstalled Rust coordinator performs one bounded retirement turn and at
most one wait. It registers interest before rechecking external readiness/time,
then checks local ownership pulses last. An armed guard cleans up every return
path; pending partial work prevents sleep. Spurious wakes retain the original
absolute deadline and schedule progress. Timeout reports expiry without treating
it as terminal completion or allowing storage reuse.

local-wait091938Z:9cases opt0/2,2compile-fail+control,6mutants;11source hashes and
21rawcommands/snapshots/HEAD/diff reverified before documentation. Owner drops
during arm/readiness, event between recheck/wait, absolute deadlines, bounded
budgets, error cleanup and retained active ownership are covered. No new failure.
Single-agent local-wait-self-review.txt explains the limits: simulated event
source only, no native atomic wait or actual sleeping-thread qualification.
The future adapter must retain events until serviced and include runnable/CQ
work. Existing ownership cores and C code are unchanged.

Next independent bounded per-request deadline/cancellation bookkeeping and
runnable-task composition. Protected10/cleanexternal61dde37 and parked kernel
base preserved. SQ remains parked/unapplied, native/fullAS3 qualification gated;
AS4/MM0-MM4, Main/private activation and128MiB guards remain. Heartbeat ACTIVE.


### Astra fixed-request deadline/cancellation bookkeeping, October 10

The uninstalled Rust fixed-owner cells now carry optional absolute deadlines and
an abort-requested bit. Only prepublication configuration is allowed; active work
cannot extend its deadline. A bounded rotating expiry scan and explicit request
cancellation issue scope-wide abort at most once per owner. Drop after cancellation
does not repeat that request. Completion metadata and storage remain retained;
authentic later WRITE success is preserved. Publication signals local progress.

Deadline092954Z:10cases opt0/2,2compile-fail+control,6mutants,10hashes/21commands.
Backing093013Z:20cases,6compile-fail+control,8mutants,5hashes/29commands. Typed
093026Z:10cases,4compile-fail+control,6mutants,8hashes/23commands. All source,
snapshot,HEAD/diff and raw diagnostics verified before documentation. C unchanged.

DEADLINE-PULSE-TEST-R1: local-progress093034Z clean profiles passed, but the new
publication pulse masked the missing-admission-signal mutant in combined tests.
Added an isolated admission-before-publication assertion; retry093109Z passes
8cases opt0/2,2compile-fail+control,6mutants,10hashes/21commands. Failed evidence
preserved. Single-agent deadline-self-review.txt records limits and test-gap fix.

Next forward these APIs through Futures/retirement queue and compose with the
simulated wait coordinator, then runnable tasks. Timers still require explicit
FixedDriver expiry scans. Protected10/cleanexternal61dde37 and parked kernel base
preserved. Native SQ stays parked; fullAS3/AS4/MM0-MM4, Main/private activation
and128MiB guards remain. Heartbeat ACTIVE.


### Astra Future/retirement timer and wait composition, October 10

Uninstalled Rust Futures forward deadline/cancel to their owned typed requests.
The retirement queue scans timers with an independent bounded rotating cursor,
including retiring drivers. The wait adapter uses the earliest remaining request
or outer deadline. Due requests left by a partial scan, or becoming due during
arming, return Retry for another bounded turn; outer timeout remains separate.
Cancellation alone never wakes a Future as completed or releases its storage.
Publication during arming prevents waiting on an obsolete deadline.

Timer-wait093908Z:9cases opt0/2,2compile-fail+control,6mutants,11hashes/21commands.
Composition regression093920Z:6cases,10hashes/21commands; local-wait093929Z:
9cases,11hashes/21commands, each with the same profiles/compile controls/mutants.
All raw source/snapshot/HEAD/diff/diagnostics verified before documentation.
Single-agent timer-wait-self-review.txt records work bounds and timer policy.
No new failure; C unchanged. Native atomic wait remains an unimplemented adapter
contract, and no actual sleeping-thread or complete async qualification is claimed.

Next bounded runnable-task ownership/dispatch and readiness composition with the
simulated wait coordinator. Protected10/cleanexternal61dde37 and parked kernel
base preserved. SQ stays parked/unapplied; fullAS3/AS4/MM0-MM4, Main/private
activation and128MiB guards remain. Heartbeat ACTIVE.


### Astra bounded local task ownership and dispatch, October 10

The uninstalled Rust dispatcher owns1..64task cells, checks capacity before its
factory, and uses exact monotonic IDs for cancellation. Each admission gets its
own atomic Waker flag; stale Wakers cannot wake a reused cell. Readiness is
cleared before poll, preserving self-wake, and rotating dispatch visits each
cell at most once per bounded turn. Completion/cancellation/unwind drops the
owned Future; cancelling fixed Futures retains active storage until real proof.

local-tasks094912Z:10cases opt0/2,2compile-fail+control,6mutants;12source hashes,
21rawcommands,snapshots,HEAD/diff reverified before documentation. Self-wake,
quiet tasks, stale handles/Wakers, unwind, capacity and actual fixed-Future
ownership covered. Single-agent local-tasks-self-review.txt records limitations.
No new failure; existing components/C unchanged. External Wakers may retain old
flag allocations beyond live-task capacity; no native memory-accounting claim.

Next compose task readiness with the simulated timer/wait coordinator's final
pre-wait predicate. Wakers only set atomic flags; no OS wake or native atomic
park is implemented. Protected10/cleanexternal61dde37 and parked kernel base
preserved. SQ stays parked/unapplied; fullAS3/AS4/MM0-MM4, Main/private activation
and128MiB guards remain. Heartbeat ACTIVE.


### Astra local task/timer/retirement wait composition, October 10

The uninstalled Rust task loop polls one bounded task quantum, then services
bounded timers and retirement even while a task keeps itself runnable. Task
readiness is checked before arming and after all event-source readiness/time
callbacks. Zero/partial task budgets and wakes during those callbacks prevent
sleep. Outer expiry prevents starting another task poll. Existing non-task wait
interfaces retain their behavior through an empty runnable predicate.

Task-loop095847Z:9cases opt0/2,2compile-fail+control,6mutants,13hashes/21commands.
Local-wait095859Z and timer-wait095916Z regressions each9cases,11hashes/21commands,
with the same profiles/controls/mutants. Source/snapshot/HEAD/diff/raw diagnostics
verified before documentation. Actual fixed Futures exercise terminal delivery,
held READ-result retirement and cancellation retention. Single-agent review in
task-loop-self-review.txt; no failures. C/kernel/SQ unchanged.

These are simulated creator-thread callback schedules. Concurrent wake after
the last predicate still needs a native combined wake/atomic-park adapter; none
is implemented or qualified. Next review independent AS3 lifecycle coverage,
remaining non-native shutdown/drain and C/Rust parity gaps. Protected10,
cleanexternal61dde37 and parked kernel base preserved. SQ stays parked/unapplied;
fullAS3/AS4/MM0-MM4, Main/private activation and128MiB guards remain. Heartbeat ACTIVE.


### Astra C deadline/cancellation parity, October 10

Uninstalled C fixed-request owners now support prepared-only absolute deadlines,
explicit scope-wide cancellation and bounded rotating expiry using existing64cells.
An enabled bit distinguishes zero from no deadline. Explicit cancel, expiry and
active-handle drop share one abort-requested bit; none releases active backing or
request metadata. Authentic later WRITE success remains success, and completed
READ views retain storage. Closed owners suppress backend abort; normal retirement
continues due-work polling. These are simulated creator-thread components only.

Host deadlines-c-20261010T101109Z:8cases, LLVM22ASan+UBSan and optimized NDEBUG
core,6mutants. Typed regression101122Z:11cases/6mutants; backing101136Z:21cases/
8mutants; retirement101143Z:8cases/6mutants, same two profiles. Source manifests,
snapshots,HEAD/diff and all raw outcomes reverified before docs:13/13/7/15sources,
25/25/25/27commands. No failed run. Single-agent self-review in
owned-clients/c-deadline-self-review.txt; not an independent audit.

Next forward C timers through the bounded retirement owner and review independent
shutdown/drain coverage. No native wake/timer or completeAS3 qualification. Rust
source unchanged; earlier Rust evidence remains scoped to its recorded snapshots.
Protected10, exact clean external61dde37 and parked patch/restored kernel verified.
SQ remains parked/unapplied; AS4/MM0-MM4/Main/private activation/128MiB guards remain.


### Astra C retirement timer forwarding, October 10

Uninstalled C retirement owner now polls deadlines across attached and retiring
clients. Earliest deadline scans at most capacity*64cells. Expiry visits at most
min(ring_budget,capacity)*min(fixed_budget,64), with a timer cursor independent
of reclamation progress. Zero budgets issue no aborts; expiry never reclaims an
entry or substitutes for terminal/local-retirement proof. C remains caller-polled.

Host retirement-timers-c-20261010T101819Z:6scenarios, LLVM22ASan+UBSan and
optimized NDEBUG-core,6mutants. Existing retirement regression101844Z:8scenarios,
same profiles/6mutants. Each15source hashes/27rawcommands, snapshots and HEAD/diff
reverified before docs. Tests cover both client states, separate cursors, zero/
partial budgets, all64driver fairness, held READ, pending request across root
shutdown, reused slots and no observed allocation during timer/progress rounds.
No failures; single-agent self-review in owned-clients/c-retirement-timer-self-review.txt.

Next audit remaining independent shutdown/drain coverage against approved AS3,
mapping existing evidence before introducing mechanisms. Current C root destruction
closes each driver and retains surviving request/result storage; it is not a native
process-exit proof. Native SQ/atomic wait and completeAS3 remain gated. Protected10,
clean exact external61dde37 and parked patch/restored kernel verified. No Main,
private activation,128MiB change, AS4/MM0-MM4 advance or independent audit claim.


### Astra independent shutdown coverage audit, October 10

Audit mapped approved shutdown/drop/drain contracts to existing ownership tests;
no new blocking shutdown API is needed for the simulated slice. Two new composed
checks cover task-owner shutdown retaining retirement charge until proof and
retirement-root shutdown waking a real task while another held READ survives.
Runtime implementation unchanged. Read owned-clients/shutdown-coverage.txt and
shutdown-coverage-audit.json for contracts, exact evidence and remaining boundaries.

Combined shutdown-audit-20261010T102835Z passes all94tests opt0/2,2compile-fail+
control,3shutdown mutants. Changed-source gaps prompted focused refreshes:
retirement102855Z8cases,deadline102904Z10cases,progress102913Z8cases, each opt0/2,
2compile-fail+control,6mutants. 13/10/10/10source hashes and15/21/21/21rawcommands
verified before docs;14historical manifests/logs audited without relabeling their
source coverage. No failures. Existing current C suites were not rerun.

No further concrete gap identified in the permitted independent simulated
fixed-I/O/cancellation/retirement slice. Next dependency is native integration,
which remains gated by parked SQ. Preserve evidence and quietly monitor call0161/
dependency changes; do not rerun unchanged suites or invent mechanisms to stay busy.
CompleteAS3,AS4,MM0-MM4 remain incomplete; heartbeat ACTIVE. Protected10, clean
external61dde37 and parked patch/restored kernel preserved. Single-agent self-review,
no independent audit, Main landing, private activation or128MiB protection change.

### Corona, October 12: SQ-1, NA-1 and the first lever-pinned EL0 probe

Counted from test.c's table rows (one row per registered test, the same derived
count the guest runners require). SQ-1 and NA-1 brought the suite to 1869
registrations, and NA-2a makes it 1870.

The new test is `loom.bridge_probe`. It spawns `/bin/loom-bridge-probe` from the
ramfs and requires the exit status that the kernel's own qualification lever
implies: 70 without it, 71 with it ([[sub-kernel-loom-bridge]]). So the same
registration passes on both images for different reasons, and a PASS line alone
does not say which kernel booted.

It was the first probe-spawning test to fail rather than skip when its binary
is absent from a ramfs that carries `bin/joey`; since 2026-10-22 every one does,
through `test_probe_lookup`. The guest runner also requires:
- the probe's own verdict line, the status line
  `loom-bridge-probe status=N expected=N`, and the ring line
  `loom-bridge-probe rings made=N retired=N expected=N`, each exactly once;
- that the baked binary matches the built one.

**Append (2026-10-14).** New tests: `extinction.tx_gate_admits_only_the_owner_once_claimed`,
`extinction.tx_wait_waits_out_a_peer_byte`, `vivarium.t1_keeps_guest_registers`.

**Append (2026-10-22).** New test: `dtb.bootargs_whole_words` ([[sub-kernel-dtb]]).

**A test that acts as another Proc.** `test_lend(p)` makes the calling thread a thread of `p` until `test_back`, with
interrupts masked between them. A switch installs the page-table root of the Proc its thread is in, and nothing installs a
kernel thread's own again; one tick in such a window left the runner on the tables of a Proc its test then freed, and the
suite died hundreds of tests later, in one that stored to a user address (S29-483, seen once in ten boots). After
every test the runner looks at its own root: `RUNNER-OFF-ITS-ROOT` names the test that lost it, and puts it back.
