# Boosty -- browser arc status (the B-arc; `docs/BROWSER-DESIGN.md`)

The authoritative pickup guide for the web-browser arc. The design document is
the plan and the research; this tracks what has LANDED and what is next. The
arc sits outside ROADMAP's eight phases and must never put the v1.0 release
candidate at risk (ROADMAP section 11; BROWSER-DESIGN section 10, risk 7).

## TL;DR

**Ratified 2026-09-21. The browser is named Boosty (the operator's cat). B-0 through B-2e have landed: JavaScriptCore runs on the device with every JIT tier (Baseline, DFG, FTL, regexp, Wasm BBQ and OMG) on one sealed code region under strict W^X. Next: the signal follow-up chunk (operator votes 2026-10-13), then B-3, the platform libraries.** The operator voted: **WebKit
first, then Servo; no stage 0 (no NetSurf, no `webfs`); the Rust `std` port
runs in parallel, owned by the aux track; effort `xhigh` throughout.** The
first implementation chunk is **B-0: JavaScriptCore alone** (`JSCOnly`, no
JIT) cross-built for `aarch64-thylacine` -- WebKit's own first step for a new
OS, and the cheap way to *measure* the anonymous-memory gaps (P1) and answer
the JIT question (B-2) instead of guessing.

## Landed chunks

| Commit | What | Witness |
|---|---|---|
| `c09141da` | `docs/BROWSER-DESIGN.md` PROPOSED: six research lanes, the tree's measured starting line, the platform tranche, the JIT mapping, the capability-graph design | docs only |
| `8cd50a2d` | RATIFIED: the vote recorded (`dec-2026-09-21-browser-engine-order`), this status doc, the NOVEL.md candidate, the track-R brief for aux (`docs/handoffs/041`) | docs only |
| `af293efc` | scripture: first-party `std` Rust on Pouch is the THIRD userspace substrate (ARCH 3.5) | docs only |
| `25df504f` | scripture + spec: the mount-table shed at pivot/chroot (#80, ARCH 9.6.10); `specs/territory_shed.tla` + 5 buggy cfgs | `specs/check-territory-shed.sh` |
| `b8b27f1d` | scripture + spec: poll re-registers every pass, owns death/stop, crosses a preemption point; `specs/poll_cpu.tla` NEW; ARCH 8.1's as-built note | `specs/check-poll.sh` 16/16 |
| `2a737959` | territory + stalk: the shed, the `..` floor, the dissolved-union degrade, the COPEN strip | suite + `symlink-probe` union-a/b/c 34/0 |
| `1f14b6c5` | poll: the re-arm, the loop's own death/stop, `sched_preempt_point`, the irqsave list ops, the two-endpoint SrvConn poll | suite; `sched.preempt_point_takes_a_pending_irq` |
| `92a9ae94` | pouch 0033-0042 + the provers + the census header + `check-patch-hunks.py` | `pouch-hello-*` legs |
| `b70e1bfd` | the WebKit port: JSCOnly JIT-off, the CMake platform/toolchain files, `CHUNK_WEBKIT`, ICU | `ls-jsc.exp` (6 legs) |
| `5c08c7fd` | journal: addenda 3-7 | docs only |
| `3df67cb0` | `vault/record/`: 43 notes -- 10 audit rounds, 27 findings, 5 changes, 1 decision, 1 arc | `quaestor lint` 0 fail |
| `7c1dc314` | scripture (#98): a poll samples remote readiness with a SNAPSHOT and arms only before it parks -- NET-DESIGN 12.2 amendment, ARCH 23.3, `dec-2026-09-28-poll-sample-arm-split` (three operator votes) | docs only |
| `866c2959` | spec (#98): `net_poll.tla` rewritten for the split (level `ready`, timed + zero-timeout poller, snapshot, settle, hung server, collector); `poll.tla` gains remote fds, the settle, the arm, sample-only passes; `specs/check-net-poll.sh` NEW | `specs/check-net-poll.sh` 15/15, `specs/check-poll.sh` 14/14, on SPEC-POLICY's TLC |
| `5caa79ae` | the userspace 9P codec becomes its own crate, `usr/lib/ninep`, re-exported as `libthyla_rs::ninep`, so that its tests run on the host (libthyla-rs cannot be host-built); 8 tests of the invariants its dossier claimed | `tools/test-rust.sh` ninep 8/8, each test seen red with its invariant broken; the 11 consumer crates build for aarch64 |
| `6a57d37a` (NP-3b) | `ninep::ready_answer`, the one decision both ready-file servers call: a SNAPSHOT (offset bit 16) answered at once even at 0, an ARM answered on arrival if already ready, any other bit refused EINVAL, the reply cut to the count (ptyfs's no longer overruns a short read); `P9_POLL_*` in `9p_wire.h` | ninep 15/15 on the host, 5 sabotages red; joey net-6b + pty-probe read both wires on the device: green, and each red (the boot extincts at the refusal check) with its server's old file |
| `f14cf395` (NP-4a) | spec (#98): a readiness read the kernel cannot send is a shortage, not an answer -- an unsent arm bounds the park by a 10 ms retry timer whose expiry is a wake, never the call's timeout; `net_poll.tla` gains `ARM_MAY_FAIL`, `PollerArmFails`, `RetryTick`; `poll.tla` lets any arm fail and gains `RetryWake`; NET-DESIGN 12.2 + ARCH 23.3 | `specs/check-net-poll.sh` 19/19 and `specs/check-poll.sh` 19/19 as claimed (first recorded as 22/22, a miscount: the script runs 19 cfgs, then and now), the older counts unchanged; 3 new reds by their named property; both new liveness properties shown able to fail |
| `76204779` (NP-4b) | the async 9P submit reports a shortage as the retryable `-P9_E_AGAIN` and keeps the session: a full tag pool is checked before the build, and a full send ring takes the op back whole (`p9_session_retract_unsent`: the tag, and the fid a never-sent Tclunk unbound) -- before, one full ring latched the whole shared session dead | `9p_client.async_send_eagain_keeps_session_alive` + `async_full_tag_pool_is_eagain`, both seen red first; suite 1734/1734 |
| `24e0ac0d` (NP-4c) | the kernel half of #98: a poll samples a remote readiness file with a SNAPSHOT its server answers at once, and decides only after every snapshot of the pass is in (a fixed 1 s fail-safe per snapshot, counted and printed as `poll: FAILSAFE`, which `tools/test.sh` fails on); the deferred read is only the pre-park ARM, a wake; an unsendable snapshot is resent every 1 ms, an unsendable arm bounds the park by the 10 ms retry timer; three Dev slots (`poll_snapshot`, `poll_snapshot_release`, `poll_arm`) replace dev9p's `.poll`, and `dev_register` refuses a partial set; the cache and `VIV_PPOLL_PROBE_MS` are deleted. Fixed in the chunk: the stranded-arm collector unlinked under its lock and flushed after it, so a close in between had its Tclunk refused and leaked the server's slot (since #294; `net_poll_teardown` `BUGGY_SPLIT_GC`) | suite 1742/1742; ten `dev9p.poll_*` tests, each seen red on its named assert (15 sabotages); on the device, answering from nothing reddens viv-pheno-probe L113; `specs/check-net-poll.sh` 20/20; NP-1..NP-4c audited by Fable 5.1, round 1 clean (0 P0 / 0 P1 / 0 P2 / 2 P3); rebased onto aux-3 `eb9a74ea` and run again at `a402cb70`: suite 1750/1750, `ci-smp-gate` all five rows (ubsan-smp8 25/25 and default-smp1 25/25; default-smp4, default-smp8 and ubsan-smp4 10/10 each), the PTY and network legs 14/14 on the CI image |
| `5771d099` (closer) | a dying thread's Tclunk goes to a pool of closer threads (FID-LIFECYCLE section 9, `dec-2026-09-28-tclunk-closer`, two operator votes): a clunk that cannot be sent on a live session returns `-P9_E_AGAIN` with its fid still bound, and `dev9p_clunk_fid` hands it to `p9_attached_defer_clunk`; one closer per session, a spare spawned by the closer that takes work or by a hand-off that finds none idle, retirees reaped; slot reservation keeps the take-back from failing; flush(5) on both sides (a Tclunk is never flushed; a flushed or abandoned walk's late reply binds its fid and the orphan sink hands it to the closer; Stratum 20a1a27 sends an executed op's reply before its Rflush); `tools/test.sh` fails on the refusal line | suite 1774/1774; 22 new or rewritten kernel tests, each seen red at its assertion (6 sabotage boots); `net_poll_teardown.tla` 2 clean + 3 red cfgs, liveness fails without WF on `CloserSend`; `9p_client.tla` clean (197 states) + 5 buggy cfgs violated; Fable 5.1 audit, 3 rounds (r1 0/0/0/6 P3 + 2 self-found, r2 0/0/0/3 P3, r3 0/0/0/1 P3), all fixed; SMP gate 5 rows x 10/10, 0 corruption; Stratum `test_9p_pool` 20/20 (red on the old pool), ctest 73/73 |
| `d73e68da` (VIV-EINTR) | a caught signal interrupts only the calls on `signal(7)`'s list, and one caught note unwinds one thread (ARCH 8.8.3; the operator's vote of 2026-09-29; scripture `54be3162`): a per-Thread `note_interruptible`, set per Linux call by the vivarium dispatcher (always / on a slow fd / never) and cleared at the dispatch exit and around a page-in; a claim the claimant holds until its EL0-return tail, which loops past the notes it discards; `child_exit`, a caught `tty:susp` and `tty:cont` now wake a caught sleeper (a lost wakeup since item 11); `accept` and `connect` are interruptible only in their waits, an interrupted handshake leaves the row `CONNECTING`, and a retry or the socket's next use (send, recv, read, write and their vector and positioned forms, `SO_ERROR`) finishes it; `SO_ERROR` reads netd's `status` without a guest fd; `ETIMEDOUT` reaches the guest as itself | suite 1797/1797 + V-1b (probe L301-L310); 23 new kernel tests, each seen red at its own assertion (sabotage boots); variant A (the old kernel) reddens L309a, B reddens L305; 8/8 boots; `viv-run` + `r5f9-ash` on the CI image; Fable 5.1 audit, 3 rounds (r1 0/0/2/2, r2 0/1/0/2 + a self-found P2, r3 0/0/0/4), every P1 and P2 fixed; each P3 fixed, owned in OPEN-BUGS, or closed with its reason; landed with NP-5, one gate run on the landed tree: suite 1800/1800, `ci-smp-gate` all five rows 10/10 (default-smp1, -smp4, -smp8; ubsan-smp4, -smp8), 0 corruption, every cfg of the specs whose modelled code it touched (scheduler, tsleep, death_wake, reader_frame, pty_stop) clean or red on its named property, 15/15 CI-image legs |
| `979250a7` (NP-5) | the vivarium polls a /net socket through a readiness Spoor cached in its socktab (`ready[]` beside the rows; each row owns one reference, and a socket's dups share one Spoor, so a connection costs netd one readiness fid per Proc), never through a transient guest fd closed by number (wrong since N-3 admitted peer threads); the poll core takes pre-resolved Spoors (`sys_poll_for_proc_spoors`, `handle_snapshot_spoor`); the cache is released with the rows -- close, dup onto, both execve sweeps and EXIT, not reap. NP-5b: connect, accept and UDP sendto/recvmsg open their /net files as private Spoors (`sys_resolve_kpath_for_proc`). NP-5c: `socket(SOCK_NONBLOCK)` and `F_SETFL` write netd's `nonblock` verb (a nonblocking read of an empty socket BLOCKED since 2026-08-31, and recvmsg answered a closed peer EAGAIN); recvmsg's 0 is 0. netd `MAX_FIDS = MAX_SLOTS * 4`, derived. Rebased onto VIV-EINTR: connect's private `data` Spoor is resolved inside VIV-EINTR's interruptible handshake (an `EINTR` still leaves the row `CONNECTING`), and `SO_ERROR`'s status read resolves through the same core | suite 1800/1800 on the landed tree (1777/1777 on NP-5 alone); `vivarium.socktab_ready_cache` (incl. the per-connection sharing), `vivarium.socktab_ready_release_paths`, `poll.pre_resolved_spoor`, each seen red; viv-pheno-probe L278-L300 on the device, each group seen red before the boot that proved it (main's kernel at L282 and L283; the per-row cache at L300; sabotages at L288, L296, L297, L298, and a hang at each half of L290); `ci-smp-gate` all five rows 10/10 (default-smp1, -smp4, -smp8; ubsan-smp4, -smp8), 0 corruption; `specs/check-poll.sh` 19/19 and `specs/check-net-poll.sh` 20/20, specs unchanged; on a CI-image bake of the landed tree, NP-4c's 14 PTY and network legs (haul-npxf and haul-post against a real npxf server) and VIV-EINTR's `r5f9-ash`: 15/15 PASS; Fable 5.1 audit, 2 rounds (r1 0/0/1/4 P3: the P2 and the tests P3 fixed, three P3 tracked to the socket object; r2 0/0/0/1 P3, documented, its derived witness queued) |
| `2c44c3bd` (flush(5)) | an interrupted 9P call honours flush(5). A caught signal no longer abandons the op. The call sends `Tflush` and waits, killable only, for the first answer: a reply that beats the `Rflush` completes the call with its result (a read keeps its bytes; a write that completed reports its count), and only an `Rflush` that comes first returns `EINTR`. A death in that wait still abandons the op (#845). A `Tflush` whose op's reply lands while it waits for ring space is taken back unsent, a tag drainer parks while another op's tag is owed, and a living owner's flushed op still counts as live on its fid (`owner_waits`). Scripture `6fcbdd86`: ARCH 8.8.3 and 21.10, and the I-10 cell. The session gains `dispatch_flushed_rmsg` (applies a reply without freeing its tag) and `flush_retract`. Two PRE-EXISTING #349 defects are fixed with it: neither `p9_client_reader_pump_once` departure signalled send progress, so a sender parked while the SQPOLL or dev9p-poll pump held the reader role slept on after it left (every freed tag and every pump departure now signal); and the reader-role handoff could designate an op whose thread sleeps on the send list, where the designation never reaches it (an op is now `sending` until `client_wait`, and the handoff skips it). Audit: r1 (Fable 5.1) 0/0/1/2, r2 (Opus 5.5 fallback) 0/1/1/2 -- its P1 was a regression in r1's fix (a take-back evaluated inside `CLIENT_UNLOCK_RET`, after the unlock; the helper now asserts the lock) --, r3 (Opus 5.5 fallback) 0/0/1/5 in the arc plus 1 pre-existing P2 owned in OPEN-BUGS (its P2 was a regression in r2's fix: hand-built test rpcs read an uninitialised `sending`), r4 (Opus 5.5 fallback) 0/0/0/4, a clean close (F4, pre-existing since #845: a Tflush's root-fid placeholder refused a root-fid setattr during any flush; F1, a stale stop snapshot in the owed check, is owned with the 9P waiters-and-stops family in OPEN-BUGS). Closes the OPEN-BUGS P1 enqueued 2026-09-29 ~16:05Z | suite 1816/1816 on `e68fb165` (a full build; V-1b PASS, whose L305 interrupts a netd-backed read); `9p_client.note_flush_{honours_late_read,rflush_first_cancels,death_abandons,reader_honours_walk,full_pool_own_reply,pump_wakes_parked_flush,reader_rflush_first,reply_beats_unsent_flush,handoff_skips_staging,staging_waits_for_owed_tag}` + `9p_client.{handoff_skips_send_parked,async_clunk_drain_waits_for_owed_tag}` + `9p_session.{flushed_reply_honoured_for_waiting_owner,flush_retract_restores_live_op,flush_owner_waits_keeps_fid_live,flush_names_no_fid}`: all 10 client flush tests RED on the pre-fix client, and each mechanism RED under its own sabotage (B..U; removing the death-in-flush-wait arm turns `death_abandons` RED); `ci-smp-gate` all five rows 10/10 (default-smp1, -smp4, -smp8; ubsan-smp4, -smp8), 0 corruption; `9p_client.tla` clean + 5 buggy cfgs as claimed (the spec does not model Tflush); on a CI-image bake, 15 legs, one attempt each, all PASS: NP-4c's 14 PTY and network legs (haul-npxf and haul-post against a real npxf server on the host) and VIV-EINTR's r5f9-ash; audit 4 rounds, 0/1/3/13 (r4 clean) |
| `718731e9` (waiters-stops) | a stopped 9P waiter parks inside the client and re-elects on resume, and a Loom ENTER waits for the reader role (DEBUG-FS 5c.6's waiters-and-stops amendment, LOOM.md 8.6 item 2; scripture `6be7af12`; no vote, since ARCH 21.10's rules stand). Every client sleep sets `stop_unwinds`, so a Ctrl-Z or a debugger stop unwinds the wait and the caller's loop parks the thread in `client_debug_stop_park`, which brackets the park with `rpc->stop_parked` under `c->lock`; the reader handoff and the tag-owed check read that flag instead of the Proc's stop flags, which a resume-then-re-stop flips while the thread never runs (`p9_rpc.owner` is gone). A handoff that leaves the role free with nobody designated wakes the client's new role-waiter list, as does the session's death, and an ENTER whose pump finds the role held hooks it beside its CQ hook. Before: a waiter stopped while the reader left re-slept on resume with its reply unread; a drainer could wait out a second stop; the handoff could designate a thread still parked; an ENTER behind another process's synchronous reader slept until unrelated traffic read its reply | suite 1847/1847 on `05250a27`, the merge with aux-3's stay-stopped (a full build; banner, no EXTINCTION, no leaked fixture); `9p_client.{stopped_waiter_elects_on_resume,stop_parked_owner_not_owed,note_flush_stop_parked_staging_not_owed,handoff_skips_restopped_owner,loom_enter_wakes_when_role_frees}`: all five RED on the pre-fix client (`cbbb1229`, 1816/1821), with `9p_client.{role_wait_contract,resumed_waiter_is_designated,handoff_skips_stop_parked}` beside them, and each mechanism RED under its own sabotage (U1, U2, O, H, P, R, L, L2, C; the map is in the journal); `loom_role.tla` clean (16804; liveness 16804; three sync ops 693366) with its five buggy cfgs and `residual_blind` as claimed, and every cfg of the touched specs as claimed on the merged tree (67/67, and aux's `check-debug-stop.sh`); `ci-smp-gate` all five rows 10/10 (default-smp1, -smp4, -smp8; ubsan-smp4, -smp8), 0 corruption; on a CI-image bake, 18 legs, one attempt each, all PASS: flush(5)'s 15 plus aux's `manual`, `dap-nora` and `nora-demo` (`haul-npxf` and `haul-post` re-run on the same image after the host's emptied npxf export tree was rebuilt; the guest had counted it right); on a Halcyon session bake (`THYLACINE_HALCYON_SESSION=1`, profile `instrument`), `ls-halcyon-session-media`, `ls-halcyon-lantern` and `ls-halcyon-lantern-haul`, one attempt each, all PASS; audit 2 rounds, 0/0/1/5 (r2 clean) |
| `bb2f284e` (signal7) | every kernel wait a listed Linux call reaches ends for a caught note (ARCH 8.8.3, VIVARIUM 6.22; scripture `5d28b427` and `94ba5327`; the operator's vote of 2026-09-29): the pipe's read and write waits, the console's three read and three write waits, `ppoll` and `pselect6` (the park, and the verdict in Linux `do_poll`'s order: ready, then the note, then the deadline), musl's `pause()`, `wait4` (`WAIT_PID_NOTEINTR`, mapped before `ECHILD`) and the futex (`TORPOR_ERR_EINTR`), all through one predicate, `thread_caught_note_unwinds`. Before, only the two 9P waits opted in, so these calls rode a caught note out and `pause()` never returned for one. A frozen console reader keeps its standing across the unwind (`Thread.cons_frozen_unwound`, cleared at exec). The process write taps the renderer drain once, after its pushes, with what went out (the operator's vote of 2026-10-05, `dec-2026-10-05-console-mirror-tap-order`, scripture `00484bb6`; LS-8 item (f) revised): a short write means the same to both sinks, and the chunk stays one unit in the drain | suite 1864/1864 + V-1b (probe L311-L318) on the landed tree; the 14 caught-note witnesses RED on the kernel without the change (1847/1861), then the round-1 pair (1861/1863) and the round-2 pair (1862/1864), each at its named assertion; probe legs L311-L317 red without the change; nine single sabotages, each red where predicted; `poll.tla`'s three new buggy cfgs red on their named properties, `specs/check-poll.sh` as claimed, and every cfg of the touched specs as claimed (37/37); `ci-smp-gate` all five rows 10/10 (default-smp1, -smp4, -smp8; ubsan-smp4, -smp8), 0 corruption; on a CI-image bake, 37 legs, one attempt each, all PASS (`r5f9-ash`, `viv-run`, `viv-console-ctrlc`, `pty-susp-pouch`, `item10-ctrlc`, `im1-sak-lever` and `ls-8c` among them; `haul-npxf`, `haul-post` and `spawn-mount-probe` against a real npxf server), with `s7-nora-probe` (a session-image leg) and `ls-jsc` (no WebKit payload) not run; Fable 5.1 audit, 2 rounds (r1 0/0/0/1, r2 0/0/0/3) beside the implementer's passes (2 P2, 3 P3): 0/0/2/7, every P2 fixed, each P3 fixed, decided by the operator (r2 F1) or owned in OPEN-BUGS (SA-4) |
| `9f187623` (nanosleep) | a Linux guest sleeps: `nanosleep` (101) and `clock_nanosleep` (115) are Tier-2 shells over one sleep core (VIVARIUM 6.29; scripture `fa8387d6`). The arguments are judged in Linux's order (the clock, then the copy-in, then the validity rule), and the clock set is derived from `clock_gettime`'s map, which now reads the clock id's low 32 bits. At the deadline the expiry wins (Linux's `do_nanosleep`): a past or zero deadline returns 0 even with a note pending, and only a note or a death before it is `EINTR`, with the time left in `rem`. The clock, not the wait, decides each 0, so a sleep never ends short. An absolute `CLOCK_REALTIME` sleep follows a clock step through a new step list on the wall clock (register-then-observe, I-9), and the counter conversion saturates above a 1 GHz counter. Before, both numbers forwarded to ENOSYS, so `busybox sleep 1` returned at once. The landing carries aux-3 `67fa034c` (tail order + Haul P3b) | suite 1876/1876 + V-1b (probe L319-L328) on the landed tree; probe L319-L327 all red (13 marks, ENOSYS) with the rows' shells refusing, the suite green; 13 single kernel sabotages in six builds, each red at its named assertion; `ci-smp-gate` all five rows 10/10 (default-smp1, -smp4, -smp8; ubsan-smp4, -smp8), 0 corruption; on a CI-image bake of the tree, `viv-run` and `r5f9-ash` PASS, one attempt each (`r5f9-ash`'s ^C now lands on a `sleep 20` that really sleeps); Fable 5.1 audit, 1 round, 0/0/1/3, every finding fixed (F1: a death mapped to 0 could reach a surviving thread); the debug-probe caught-step leg (aux-3) failed about half the time and now steps once first, 12/12 under a loop |
| `a16215e4` (loom-mc) | a Loom ring's waiters read every 9P client it has an op on, over a ready stream only (LOOM.md 8.6, ARCH 21.10; scripture `78d6714b9`; the operator's vote of 2026-10-06, "waiters fan in"). Two mandatory transport ops: `recv_ready` (a recv would not block, sampled with its hook filed) and `recv_now` (read what is waiting, never sleep). `p9_client_reader_pump_ready` reads one frame with `recv_now` and leaves a frame found in part with the client (`c->rx_got`), so no pump waits on a server; `p9_client_reader_hook` files one hook per client (role list while held, readiness while free). The ENTER and the SQPOLL kthread share a 64-client fan-in set, park on the hooks and the CQ, and sleep only if `drive_gen` has not moved; the dev9p poll kthread reads every QTPOLL client (no cap). The deadline machinery is deleted. Closes OPEN-BUGS 10-05 07:52Z (multi-client P2), 09-30 15:04Z, 09-30 11:01Z (ENTER half), 10-06 16:20Z and 17:20Z (S-3), and seams 221 and 223. Audit: Fable r1 0/0/0/3 + self-audit S-1/S-3/S-5 (P1s it missed), Fable r2 0/0/0/4. Suite 1898/1898; The SMP gate (ci-smp-gate, N=10 each): default-smp1/4/8 and ubsan-smp4/8 all PASS, 50/50 boots, 0 corruption (20:13Z). ls-ci and ls-8c on a --config ci bake in a worktree: PASS, first attempt each (20:22Z, 20:23Z).. |
| `4fddeef4` (devno-u64) | the kernel's device number is 64 bits and never reused, and `t_stat.devno` carries all of it at offset 80 (widened in place over `_pad_dev`, operator vote 09-28); every stored copy pinned to the Spoor field's width; diorama's maps device column agrees with `st_dev`. Closes OPEN-BUGS 09-28 (devno wrap) and 10-06 19:19Z. Suite 1902/1902; ci-smp-gate N=10 over default-smp1/4/8 and ubsan-smp4/8: 50/50, 0 corruption (22:01Z); ls-ci PASS on a --config ci bake of 0abf1af67 (the tip but for one test-only commit), first attempt. |
| `ea18b94c` (seam-90) | a blocking 9P reader unwinds at any byte for a death, a stop or a caught note, and the client keeps the partial frame for the next reader (ARCH 8.8.1.1 rewritten; operator votes 2026-10-06 21:03Z and 22:15Z, `dec-2026-10-06-seam90-unwind-any-byte`). `reader_recv_frame` holds `stop_unwinds` for the whole recv; `thread_reader_blocks_death` deleted. `reader_frame.tla` rewritten (a server that may stop for good): clean 39/39/34, discard violates NoDesync, the old rule violates EventuallyUnwinds. Closes `seam-90-hung-server`. Also: notes_deliver_tail's missing return (since bbc7ab90a) + `-Werror=return-type`. Audit Fable r1 0/0/0/4, r2 0/0/0/3. Suite 1904/1904 (seam90), 1909/1909 with aux-3 merged; ci-smp-gate N=10 50/50 PASS, ls-ci PASS. |
| `d5326904` (tag pool) | the 9P tag table grows in 64-entry chunks to the 16-bit tag space; ops and async ops each have a share, and a Tflush always finds a tag; a sync op waits for a tag instead of failing EIO; the reader applies every sync reply, so a stopped thread holds no tag (ARCH 21.11; operator votes 2026-10-07, `dec-2026-10-07-tag-pool`). `Dev.close` returns `int`, and `close(2)` reports a failed write-behind flush as EIO with the fd closed (`dec-2026-10-07-close-eio`). `tag_pool.tla`: clean 268 states, three buggy cfgs violate. Closes `seam-9p-tag-block-on-full` and `seam-wb-close-flush-slot`; opens `seam-9p-async-share-poll-reserve`. Audit Fable r1 0/0/0/8, closed. Suite 1917/1917; ci-smp-gate N=10 50/50 PASS (5 rows, no corruption); ls-ci PASS (55 s) |
| `ef64e4b3` (exit-close + Loom write-behind) | the at-exit close no longer waits on a server no death can interrupt: a clunk on a thread no death reaches never waits (`p9_client_clunk_nowait`), a flush a death ends keeps its run, an explicit kill forces the final close (`PROC_FLAG_EXIT_CLOSE_FORCED`, also on the first kill once exits() has begun closing), and the closer finishes a close that may not wait: it writes the staged run (retrying -EIO), then clunks (ARCH 7.9.1; operator vote 2026-10-07, `dec-2026-10-07-exit-close`). Loom's SQPOLL join sets `death_held`, which no kill lifts. A Loom registration flushes dev9p's staged run, fails on a latched flush error, stops staging and drops the file's Larder pages (OPEN-BUGS 09:12Z). Stopping staging clears only the append anchor, never eligibility, and frees the dead buffer. `check-net-poll.sh` now runs `net_poll_teardown_buggy_no_closer`. Closes `seam-close-flush-unbounded`. Audits: exit-close Fable r1 0/0/1/6; Loom Fable r1 0/0/1/4, r2 0/0/0/6; all closed. Suite 1935/1935; ci-smp-gate N=10 50/50 PASS (5 rows, no corruption); `check-net-poll.sh` clean; ls-ci NOT RUN (7.7 GiB free disk, a CI bake would not fit; owed) |
| `271bb358` (B-2a + B-2b) | the code region is a reservation: demand-zero, each touched page charged once through either alias, the footprint (pages and pagemap nodes) refunded by destroy; `SYS_ICACHE_SYNC` syncs only committed pages and invalidates the whole I-cache on a non-PIPT core, as Linux's `sync_icache_aliases` does (ARCH 25.4 and LLVM-DESIGN 16.18 corrected, `4f34abc78`). The writer alias hardened (operator votes 2026-09-28 and 2026-10-07): each alias at its own random address; the thunk in a region born sealed (`SYS_JIT_CREATE_SEALED`, 127: execute-only, no writer ever; `dec-2026-10-07-jit-sealed-thunk`); every user copy the kernel makes is `LDTR`/`STTR`; `/proc/<pid>/maps` withholds a code row's addresses from a reader without debug authority over the target (`dec-2026-10-07-maps-code-redaction`); the I-39 image join counts a space holding a code alias as `CAP_JIT` (`AddrSpace.code_vmas`), and the diorama refuses to serve while it holds an elevation-only cap. `SYS_LOOM_REGISTER` returns -errno (`dec-2026-10-07-loom-register-errno`), and a caught note keeps a write-behind run. Audits: B-2a Fable r1 0/0/2/2; B-2b Fable r1 0/0/0/4, r2 0/0/0/3 plus the self-found join defect, r3 0/0/0/3; closed. Suite 1955/1955; fourteen RED runs, each red at its predicted tests; ci-smp-gate N=10 50/50 PASS (5 rows, no corruption); test-fault 8/8 PASS; burrow, capacity and cow specs clean, every buggy cfg violates; the clade gates PASS (llvmpipe's JIT from aliases ~46 TiB apart); ls-ci PASS on main `4b48cb0f6` (a `--config ci` worktree bake; 71 s, first attempt); `ls-jsc` is B-2c's gate |
| `04d32797` (capmark: the image's holder record; between B-2b and B-2c) | an address space records every Proc that has left it: `AddrSpace.caps_ever` and `guards_ever` (80 bytes) hold the OR of each departed holder's caps and its NODUMP / NOTRACE / DEBUG_TAINTED bits, written at the ZOMBIE transition and the exec swap (both under `g_proc_table_lock`) and at `proc_free`, and ORed into the I-39 image join before its fast path, so the debug cover, both seals and the elevation taint weigh holders that are gone. Closes B-2b audit r3 F3 (an `RFMEM` child kept a reaped driver's MMIO/DMA window and a capless peer covered it), the seal half (a sealed parent's `RFMEM` child read unsealed after the reap) and DEBUG-FS 3.3's reap window; retires B-2b's code-alias count. Operator vote 2026-10-08 (`dec-2026-10-08-image-holder-record`; I-39 reworded "maps it or ever has"). Audit Fable 5.1 r1 0/0/1/3, closed. | suite 1959/1959; RED R1-R5, each red at its predicted tests; test-fault 8/8; ci-smp-gate N=10 50/50 (5 rows, no corruption); no spec models the join |
| `b7486e6b` (vmaguard: the VMA list linkage guard; between capmark and B-2c) | `vma_remove_in` extincts on a Vma its address space's list does not hold (`vma_linked_in`: the predecessor, or the head for the first mapping, points at it and the successor points back -- Linux's `CONFIG_LIST_HARDENED` check), where a second remove of the first mapping used to wipe the list silently; `vma_insert_in` refuses the sole mapping too. Corona's ask (yip 0202): capmark had retired `code_vmas`, the one loud signal. The audit found a pre-existing P1 one file over: the Weft orphan reaper re-read `q->as` after dropping the table lock, so an exec in the window left the old space locked and exec's drain spun forever; the find now hands back the space it locked and the sweep unmaps through that pointer (`burrow_unmap_in`), taking no reference (the `ref == 1` sole oracle stays true). Also closed: a pre-existing use-after-free race between the reaper and the device-death quiesce's lock-free VMA walk (the find skips an exit-closing Proc's sole space; the quiesce passes the space lock first). Audit Fable 5.1 r1 0/1/0/3, r2 0/1/0/4 plus one self-found, r3 0/0/0/3; closed. | RED in its own worktree (10:05-10:26Z): base and green 1963/1963 (main's 1959 plus four new witnesses), R1-R5 each red at its predicted assertion and nowhere else, M1/M3/M5 extinct with the guard's message inside the named scratch test, MX (both guards off) the three predicted FAILs; on b7486e6b4: suite 1963/1963, test-fault 8/8, ci-smp-gate N=10 50/50 over default-smp1/4/8 and ubsan-smp4/8, no corruption (10:26-11:49Z). No spec models the VMA list or the reaper; `burrow_unmap_in` is the old body against a named space, so `burrow.tla`'s mapping counts are untouched and no buggy cfg is owed. |
| `bc05696f` (weftpark: the live weft reaper never sweeps a test's binding; after vmaguard) | The G-3 reaper tests ran beside the live reaper thread, which sweeps every second on the real clock once anything is registered; a live sweep landing between a test's kill and its own sweeps stamped the binding with real uptime (reclaim one sweep early) or reclaimed it outright, so a suite boot's verdict depended on timing. Test registrations now mark the binding `reap_test_only` (test builds only) and wake nothing; the thread's sweep skips marked bindings and `weft_reap_sweep_for_test` sweeps only them. Witness `weft.reap_live_sweep_leaves_test_bindings`. From vmaguard audit r2 F4 (OPEN-BUGS 10-08 (b)). Audit Fable 5.1 r1 0/0/0/4, clean. | Gates on bc05696fa: RED 4/4 as predicted (base and green 1964/1964; W1 red only at the witness's live-sweep line; W2 red at the witness plus the five converted tests whose own sweep must reclaim); ci-smp-gate N=10 50/50 (default smp1/4/8, UBSan smp4/8, no corruption). |
| `8fbaa39d` (execquiesce: exec resets the image's devices; after weftpark) | Exec drained the old address space with no device reset, so a driver's mapping-only DMA buffer freed under an armed device (RW-7 R3-F1 on exec; vmaguard r2 lead, OPEN-BUGS 10-08 (a)). Operator vote 2026-10-08: exec resets the image's devices. `addrspace_unref` = `addrspace_release` + `addrspace_destroy`; exec runs death's handle-table walk exactly when its own drop is the last, before the drain; the LAST reference runs the mapped-device walk before `vma_drain_in`, closing a pre-existing race where two departing holders each read the other's reference and both skipped it. Residual by the vote: an exec whose drop is not the last resets nothing. Audit Fable 5.1 r1 0/0/0/6, r2 0/0/0/3; closed. | Gates on 8fbaa39d0 (rebased on weftpark 41ad15031): RED 6/6 as predicted (S1/S2/S6 at their predicted lines; S3-S5 after the tests were made to release their fixtures before asserting, with no driver collateral; base and green 1965/1965 pre-rebase); suite 1966/1966; test-fault 8/8 PASS; ci-smp-gate N=10 50/50 (default smp1/4/8, UBSan smp4/8, no corruption). |
| `8337ea211` (groupstatus: a dying group keeps its status; preempted B-2c) | B-2c's ls-jsc showed a false `user fault: snare:bus` after jsc's clean exit: a peer's 9P text page-in was abandoned by the group's own death, and `exits_code`'s last-thread path could record that thread's status over the group's claim (I-24; witnesses reaped 1 instead of 7). `exits_code` leaves as a peer when `group_exit_msg` is set (first claim wins); `userland_demand_page` answers `FAULT_USER_DYING` for an unresolved user fault while death is pending (sampled before and after); the EL0 arm returns for a group death and acts at the fault for a terminate latch (`notes_fault_dying_latch`), since the tail defers inside a handler and on a bad SP_EL0. Audit Fable 5.1 r1 0/1/0/4 (the latch livelock), r2 0/0/0/3; closed. Found on the way: L285 (a caught SIGCHLD unwinds a peer poller, pre-existing; probe retry; kernel half is an operator vote) and #964 re-enqueued. | On the stacked tip 512383b31 (groupstatus + SQ-1): suite 1975/1975; test-fault 8/8; ci-smp-gate N=10 50/50 (default smp1/4/8, UBSan smp4/8, no corruption); the production shape (KERNEL_TESTS off) builds, boots and logs in. groupstatus alone at f4d6b1152: suite 1972/1972. REDs: removing the fault-arm call -> L329/L330 "hung"; breaking the helper -> the three new kernel tests fail (1969/1972); breaking only the stale clear -> the stale test alone (1971/1972); exiting with snare:segv -> only the live test's message assertion (1971/1972). L285: the forced construction failed every boot before the probe fix (r=-4, identical on main a7353c36f) and passes 2/2 after it, with a leg proving the retry ran. death_wake.tla clean (1422 distinct, EventuallyReaps) and its buggy cfg violates NoLostDeathWake; the model covers the cascade and the reap, not which status the ZOMBIE records, which rests on the two kernel witnesses. |
| `2c038fce1` (SQ-1, Corona's fix ported to main; stacked on groupstatus) | `loom_drain_sq` published `sq_head` before the index read and the SQE copy, so an SQPOLL producer could refill the position under the old claim (I-29). `loom_sq_release` is now the only writer of either head, after the copy or drop; spec `loom_sq.tla`. Corona: spec, fix, Fable 5.1 audit 0/0/1/4; main: build, gates, land. | Stacked tip 512383b31: suite 1975/1975; Corona's M1/M2 red exactly at the named assertions; TLC loom_sq 5/5 and loom.tla 9/9 as predicted; ci-smp-gate N=10 50/50; test-fault 8/8; production shape PASS. |
| `3f4896413` (Loom setup: own reference across the install; the rollback settles; Corona's fix ported to main) | `sys_loom_setup_for_proc` wrote through the Loom after `handle_alloc` adopted its only reference, so a sibling's close of the new fd freed it under those stores (P1, EL0-reachable UAF write); the params-copyout rollback unmapped the ring with no payer, leaking its charge (P3, I-32). Setup takes its own reference before the install; `sys_loom_setup_rollback` detaches through the settling path. Corona: fix, NA-1 audit (Fable 5.1) clean on both; main: build, gates, land. | suite 1977/1977; Corona's M4/M5 red exactly at the named tests; test-fault 8/8; ci-smp-gate N=10 50/50; production shape PASS. |
| `d7728c93e..e61975590` (notetarget: every EL0 return delivers notes; a caught note goes to a thread that can take it soon; #964 + L285, preempted B-2c) | The IRQ-from-EL0 vector returned with no notes leg, so a thread computing at EL0 never met its queue: Ctrl-C did not end a native spinner and a phenotype spinner's handler never ran (#964). And ARCH 8.8.3 let a caught note unwind whichever sleeper claimed first, so a child's SIGCHLD returned a worker's `ppoll` -EINTR while main ran (L285). Operator votes 2026-10-12: prefer the running/main thread, native and phenotype alike; fix #964 with it; model it first. The 0x480 slot branches into `.Lel0_return`; a posted caught note designates one thread (poster, main, awake, then sleepers) under the pick's `wait_lock`, handed on at a wait that cannot unwind for it and at exit, kicked when running, with a bounded re-pick and a wake-all fallback; native Procs only kick. New spec caught_target.tla; tail_order.tla gains the IRQ entry. Fable 5.1 r1 0/0/0/6, closed. | suite 1984/1984; 15 REDs, each red at its named assertion (k6 only after its test gained an awake-main shape); check-caught-target + check-tail-order as claimed; caught_target_3t stopped at the disk floor at 12789190 distinct, invariants holding, NoStrand not judged; test-fault 8/8; ci-smp-gate N=10 50/50; production shape PASS. |
| `372594867..5597a17b0` (B-2c: JavaScriptCore's Baseline and regexp JITs on one sealed code region) | Patch 0002 puts JSC's separated-WX heap on one 64 MiB `SYS_JIT_CREATE` region with no jump islands; the pool is the exec alias, the writer address lives only in a 33-word thunk hand-encoded by `usr/lib/thylajit/thyla_jit_thunk.h` and sealed execute-only, which traps on any write outside the region; `jsc` takes `CAP_JIT` by the SELF form before `JSC::initialize` (`--thylacine-no-cap-jit` denies it and the interpreters run); every tier is built and DFG/FTL/BBQ/OMG are held off at run time (vote 2026-10-08). `pouch-hello-jitthunk` witnesses the bounds. Fable 5.1 r1 0/0/0/7 + r2 0/0/0/4, closed. Found on the way: B-0's GC suspend crash (the next chunk) and Pouch's silent `abort()`. | ls-jsc PASS on the rebased tip 5597a17b0 (3 builds: 15:09Z, 15:34Z, 15:55Z); SunSpider 1.0.2 112 ms with the JIT vs 352 ms denied, the int32 loop 442 vs 931 ms; six REDs each red at its predicted first leg (thunk check 1 -> thunk-oob 8@-8 snare:segv; check 2 -> thunk-oob 1@end snare:segv; no DFG gate -> dfg JSCP-TRUE-TRUE; only the DFG gate -> tiers JSCO-0-1-1-1-1-1; CAP_JIT despite the flag -> jit-deny; CAP_JIT after JSC::initialize -> jit JSCG-FALSE); suite 1984/1984 on the default image; test-fault 8/8; ci-smp-gate N=10 50/50 (default smp1/4/8, ubsan smp4/8), 0 corruption; check-production --all PASS (the lean image builds, boots, and both dev accounts log in) |
| `bb70e7f18..0b4276ce0` (gcpark: the collector's scan without a suspend; Pouch abort as a signalled death; between B-2c and B-2d) | **gcpark-a:** patch 0003 -- every release of heap access parks a copy of the thread's stack and callee-saved registers (`MachineThreads::parkCurrentThread`), every acquire unparks, and `gatherFromParkedThreads` replaces the `Thread::suspend` loop; an unparked group thread is a named FATAL. The WebKit series check compares the exact built tree, and forage refuses a patch outside the sparse cone. Operator votes 2026-10-12 (cooperative scan; land B-2c first). Audit Fable 5.1 r1 0/0/1/5, closed. **gcpark-b:** `abort()` executes `brk #0xab06` and dies of the new kernel-only fault note `snare:abort` (SIGABRT) with the usual `user fault:` line; every death by a note records its signal (`term_sig`, the group's set once by the first claim); a packed wait word reads `WIFSIGNALED` (new `WAIT_PACKED`, 8), Pouch's `waitpid` asks for it, ut's job-control `$status` is 128 + signal; raw native waits still read 1 (votes 2026-10-12 18:02Z, `dec-2026-10-12-abort-signalled-death`). Audit Fable 5.1 r1 0/0/0/7, closed (F1 F2 F6 F7 fixed; F3 and F5 are operator vote items, F4 is queued with Pouch's `raise(SIGABRT)`). Found on the way: `raise(SIGABRT)` answers EINVAL (OPEN-BUGS). | On the tip 0b4276ce0: ls-jsc PASS on the CI image, all 25 legs (jsc relinked against the new Pouch, its `abort()` disassembles to `brk #0xab06`; SunSpider 1.0.2 111 ms with the JIT vs 363 ms denied, the int32 loop 450 vs 962 ms); pty-4 PASS (`$status` 130 after `fg` + Ctrl-C); suite 1991/1991 on the default image (deaths legs abort and assert -> SIGABRT, `brk #1` -> SIGTRAP, a NULL store -> SIGSEGV; three `snare:abort` console lines; the dlopen RELRO legs read SIGSEGV); test-fault 8/8; ci-smp-gate N=10 50/50 (default smp1/4/8, UBSan smp4/8), 0 corruption; check-production --all PASS (the lean image builds, boots, and both dev accounts log in) |
| `1685982a2..e693ca4d2` (B-2d: JavaScriptCore's DFG on the sealed code region) | Patch 0004 lets the DFG run (FTL/BBQ/OMG stay off). The linked DFG rewrites code that runs, and the collector (world stopped, the JS thread parked) or a JSLock's previous holder on another CPU can be the writer, while `SYS_ICACHE_SYNC` synchronizes only the calling CPU: `MachineThreads::unparkCurrentThread`, the one point every resume passes since gcpark, now runs an ISB first, and `build_jsc` refuses a jsc without it. The 26-bit branch encoders release-assert their range. Fable 5.1 r1 0/1/1/2 closed. On device: ls-jsc 34/34 x5; SunSpider 68 / 105 / 346 ms (all JITs / DFG off / denied); suite 1991/1991; test-fault 8/8; ci-smp-gate N=10 50/50; check-production PASS. |
| `a34e48ca1..823415ae1` (B-2e1: JavaScriptCore's FTL on the sealed code region) | Patch 0005 lets the FTL run (BBQ/OMG stay off); its one new kind of rewrite, property caches that are code, rewrites more than one instruction only on the JS thread. Every Wasm instance (`JSWebAssemblyInstance::finalizeCreation`) and `Wasm::Module::compileSync` run an ISB before exit stubs another CPU wrote (the validation plan's worklist thread; a gap live since B-2c). WTF's worker threads get 1 MiB stacks, not musl's 128 KiB. `build_jsc` asks four functions for an `isb` and checks `finalizeCreation`'s comes before the start function. Fable 5.1 r1 0/0/0/3 closed. On device: ls-jsc 45/45; REDs at the build check, tiers, ftl-osr and stack (ftl-ic is functional only); SunSpider 95 ms all JITs, 68 FTL off, 107 DFG off, 342 denied (the FTL slower on short runs); suite 1991/1991, test-fault 8/8, ci-smp-gate N=10 50/50, check-production PASS. |
| `e06bdd38f..c5342df5f` (B-2e2: the address space's CPUs synchronized on request) | `SYS_ICACHE_SYNC_SPACE` (128, no arguments, no capability; operator vote 2026-10-13): every switch records the space the CPU installs and executes `DSB ISH`; the call interrupts every other CPU whose record names the caller's space and waits, IRQs on and with no timeout, until a handler on each has observed its request and returned (a CSE). The barrier IPI is acknowledged by ticket, `gic_synchronize_cpu` included, closing a pre-existing race in the ITS drain (an earlier sender's late increment satisfied a later caller); the GICv3 acknowledge executes `DSB SY` after the IAR read. `JIT_REGION_MAX` 128 MiB; the vivarium's ceiling 128 with a per-number check against Linux's `restart_syscall`. Self-audit S1 + Fable 5.1 r1 0/0/0/4 closed. REDs at every witness; ls-jsc 45/45 x2 on the CI image; suite 1993/1993, test-fault 8/8, ci-smp-gate N=10 50/50, check-production PASS. |
| `751e5a27f..10a0c3f8c` (B-2e3: JavaScriptCore's Wasm BBQ and OMG on the space sync) | Patch 0006 lets BBQ and OMG run, the last tiers held off: `Wasm::resetInstructionCacheOnAllThreads` calls `SYS_ICACHE_SYNC_SPACE` in place of upstream's signal walk of the Wasm threads (its tracking compiled out), and `build_jsc` refuses a jsc whose function does not issue it; the pool is 128 MiB; with no fault handler `maxAcceptableOffsetForNullReference` answers -1, so BBQ and OMG keep the `ref.cast` null check they elided (an upstream defect, reproduced on the macOS jsc with its handler off); the Wasm exit stubs ask the pool CanFail, so a full pool is a `CompileError` or a `LinkError`, not a crash. Self-audit S1 (every Wasm leg now needs its exit status as well as its reading) + Fable 5.1 r1 0/0/0/3, closed. | ls-jsc 58/58 x2 on the WIP 1dbd72da1, 59/59 on the close and 59/59 twice at the land gates; eight REDs, each red at its leg (the walk restored -> `wasm-tier` and, after S1, `wasm-sync` snare:abort; null offset 0 -> `refcast-bbq` snare:segv at 0x2; MustSucceed -> `wasm-canfail` COMPILED-COMPILED; the force-off back -> `tiers` JSCO-1-1-0-0-1-1; no caller repatch -> `wasm-patch` 10-1-10, twice; only the binding MustSucceed -> `wasm-canfail-group` INSTANCE); a 1e8 Wasm loop 123 ms in OMG, 260 BBQ, 875 interpreted; SunSpider 90 ms; suite 1993/1993; test-fault 8/8; ci-smp-gate N=10 50/50 (default smp1/4/8, UBSan smp4/8), 0 corruption; check-production --all PASS |
| `c0fa40fa1..37269d75a` (sig S-1: the exit wins in the final close; ut packs every wait; after B-2e3) | A kill that lands while a Proc committed to exit runs its final close now forces the close and nothing else: `thread_exit_self`'s last-out reads the group's claim and marks the close in one `g_proc_table_lock` hold, as `exits_term` already read it before its close (`dec-2026-10-13-exit-wins-final-close`). The same hold closes a gap present since #68: the mark was stored outside the lock, so a kill between the unlock and that store forced nothing and a close stuck on a server could keep the dying Proc forever. ut passes `T_WAIT_PACKED` at its eight raw wait sites and decodes once, so `$status` is 128 plus the signal in scripts and substitutions as at the prompt (`dec-2026-10-13-ut-status-packed`). Fable 5.1 r1 0/0/1/4, closed. | `p9_closer.kill_in_final_close_keeps_exit` and `p9_closer.kill_at_final_close_start_forces_it` (both fail with the claim read after the close again; only the second without the mark in the hold); pty-4 130 / 139 / 139, each ut RED red at its leg; land gates: CI image (b2c): build, ls-jsc 59/59, pty-4 PASS (FG 130, CS 139, SX 139). Default image: build, suite 1995/1995, test-fault 8/8, ci-smp-gate N=10 50/50 (default smp1/4/8, UBSan smp4/8), 0 corruption, check-production --all PASS. |
| `58d70f702..66a8b175a` (sig S-2: the `term` note; the phenotype's kill family; after S-1) | `SIGTERM` has its own note, `term`: catchable, terminating by default, recorded as `SIGTERM` (`dec-2026-10-13-term-note`), with its own terminate latch. `proc_flags` had no free bit, so the caught-note latch and claim moved to `Proc.note_caught`. The Linux phenotype's `kill`, `tkill` and `tgkill` post only through `SYS_POSTNOTE`'s own arms, so a guest reaches exactly the Procs Pouch's `kill` reaches (`dec-2026-10-13-phenotype-kill-family`); a self-directed snare signal is the caller's own death; a zombie child accepts a signal, as on Linux. Pouch 0049 maps `SIGTERM` to `term`, and its `raise(SIGABRT)` is `abort()`. ut's `kill` sends `term` by default (vote 8). Fable 5.1 r1 0/0/0/6 + 1 P3 from corona, closed. | `notes.term_die_pending`, `notes.kill_family_gate`, `vivarium.kill_decide`, the default tables derived from `g_known_notes`; pouch-hello-signals' term legs and deaths; u-job-test 12 (143); u-7-test flow 5; viv-pheno-probe L334-L338. Ten device REDs, each red at its own leg: the kernel tests (term on interrupt's latch, the gate skipped, the terminate table without term, SIGHUP posted: 1993/1998; a dead child back to ESRCH: 1997/1998); the probe legs L334-L338 (each with the kernel suite green); Pouch (SIGTERM back to `interrupt`; the self-SIGABRT redirect gone, with kill's SIGTERM sent as SIGINT: raise, killself and term deaths all red); ut (the default back to `interrupt`: u-job-test and u-7-test both red). Land gates: CI image (b2c, with the webkit fork at 7cf380d5ea): build, ls-jsc 59/59, pty-4 PASS (FG 130, CS 139, SX 139). Default image: build, suite PASS (1998/1998, boot OK), test-fault 8/8, ci-smp-gate N=10 50/50 (default smp1/4/8, UBSan smp4/8), 0 corruption, check-production --all PASS. |
| `53d5ac122..cdfe2e22d` (sig S-3: SYS_POSTNOTE answers errnos; a self-posted fault snare; Go sends notes; after S-2) | Every `SYS_POSTNOTE` refusal is its own errno, never -1: `ESRCH`, `EACCES` (the parent gate; Pouch and the phenotype spell it `EPERM`), `EAGAIN`, `EINVAL`, `EFAULT`; the name is judged before the target is looked for, and a dead, unreaped child accepts a name it may be sent. The self arm ends the caller through `proc_fault_terminate` for `snare:segv`/`bus`/`ill`/`fpe`/`abort` -- the phenotype's self-death set. Pouch 0050: `raise`/self `kill` of SIGSEGV, SIGBUS, SIGILL, SIGFPE die of that signal. libthyla-rs and ut's `kill` name the reason. go-thylacine (local): `Signal` posts any note but `kill`; `Wait` reads the packed word. Fable 5.1 r1 1/1/0/1 + r2 0/0/0/4, all fixed. | `notes.postnote_errnos`, `notes.self_death_snare`, `notes.kill_family_gate`, `tty.note_post_gate`; pouch-hello-signals' self-fault and errnos legs; u-job-test 11b and 12; go-exec checks 3-4. Twelve REDs at 90e147757, each red at its own leg. Kernel: the gate answering PERM plus `snare:align` in the self set (1998/2000: postnote_errnos, self_death_snare); viv_kill's EPERM mapping gone plus a full queue back to -1 (1996/2000: four tests); a dead child refused again (1998/2000); ESRCH and an unknown name back to -1 (1997/2000); the name no longer judged first (1999/2000). Device, each with the kernel suite green: the syscall's self-snare branch gone (the four self-fault deaths read status 0); Pouch's EACCES mapping and raise's snare gone (kill(parent) reads errno 13; raise-segv and raise-ill read 0 while kill's two stay signalled); ESRCH flattened to -1 at the syscall (Pouch reads EIO, u-job-test's reaped pid and go-exec's missing pid red); the name no longer judged first, with the kernel's pins silenced (u-job-test 12's bad name to the dead child reads 0); ut's two messages swapped (u-job-test 11b). Go, on a private copy of the fork: Signal through ctl again (EPERM); the raw wait word again (/bin/false reads -1, the packed decode's first consumer). The closing green run: 2000/2000 and every device leg green. Two mistakes in my runner cost a re-run: its `G*` case matched `GREEN` first, so the first closing run never ran, and D4's silencing predated round 2's two new pins, so its first run went red in the kernel suite and hid the device leg. Land gates: Two reds at 90e147757, each hunted to an observed cause and fixed: pty-4's type-ahead anchor required a CRLF that tapestryd's bare-LF test-mode line can split (a witness defect, also red on main; a5dd0cb9c), and p9_closer.kill_in_final_close_keeps_exit's smp8 red was a lost store of the mq loopback's EAGAIN budget in the test (a29cef5ac; Fable 5.1 0/0/0/4, fixed 43d18cac4), verified by a 300-trial in-boot hunt -- Mac default-smp8 40/40 and thyla-pi KVM smp8 200/200, against about one boot in six to twenty-three before. On cdfe2e22d: CI image (b2c, webkit fork 7cf380d5ea): build, ls-jsc 59/59, pty-4 PASS (FG 130, CS 139, SX 139). Default image: build, suite PASS (2000/2000, boot OK), test-fault 8/8, ci-smp-gate N=10 50/50 (default smp1/4/8, UBSan smp4/8), 0 corruption, check-production --all PASS. |

## B-0 (built, audited over ten rounds, gated; landed as nine commits)

The working history is the branch `browser-b0` (46 commits, most of them labelled WIP and ungated as
they went). It was landed as nine coherent commits so that `main` stays bisectable -- the landed tree
is byte-identical to the branch's, checked with `git diff`. The per-step hashes cited in
`docs/JOURNAL.md` and in the `vault/record/` notes name working-branch commits.

The arc's record plane is `vault/record/`: one `chg` per change, one `adt` per audit round, one `fnd`
per finding, and `dec-2026-09-22-point-now-model-next` for the one decision that was the operator's.

**JavaScriptCore runs on Thylacine** (2026-09-21, HVF, JIT off = asm LLInt + IPInt).
WebKit `webkitgtk-2.54.0`, `PORT=JSCOnly`, static, against ICU 78.3; a 60 MB `ET_EXEC`
with no `PT_DYNAMIC` and no W+X segment. Measured on the device:

| Check | Result |
|---|---|
| `print("hello-" + 6*7)` | `hello-42` |
| `new Intl.NumberFormat("de-DE").format(1234567.891)` | `1.234.567,891` (ICU + its data) |
| runaway recursion in `try/catch` | `RangeError`, graceful |
| `a.push()` x 400,000 (ints, then objects); `new Array(300000)` filled | all reach the end |
| `new Uint8Array(N << 20)`, N = 1..256 | all succeed, last byte written |
| `typeof WebAssembly`, `WebAssembly.validate(header)` | `object`, `true` |
| `fib(30)` on the interpreter | 832040 in 71-72 ms |
| ICU's own `genrb` tool (same toolchain) | runs, prints its ICU 78.3 usage |

**All of WTF compiled against Pouch unpatched except five files**; all of JavaScriptCore
except two. The whole WebKit-side delta is `usr/ports/webkit/patches/0001` (10 files, +60/-3):
an `OS(THYLACINE)` guard; `cacheFlush` -> `SYS_ICACHE_SYNC`, fatal on failure; the ELF
branches of `InlineASM.h` and offlineasm's `globaladdr`; an upstream bit-rot fix in
`MemoryFootprintGeneric.cpp`; the Wasm fault handler compiled out where no machine context
exists (upstream never builds Wasm-on + no-machine-context); `OptionsJSCOnly` API tests off;
and three tolerances listed as findings F3-F5 below.

**Three Pouch libc bugs found and fixed on this branch** (each a libc-only change, no kernel),
and a fourth found and deliberately NOT fixed here:
- `0033` -- `pthread_getattr_np()` told every program its main-thread stack is ONE PAGE
  (upstream probes with `mremap`, which the seam ENOSYSes). Measured `size=4096`; real is
  1 MiB. JSC threw a stack overflow on its first call and could not print it. Pinned by a
  two-sided check in `pouch-hello-threads`. **The aux Rust-`std` track would have hit this
  too** (std's main-thread guard).
- `0034` -- `sysconf(_SC_PHYS_PAGES)` returned UNINITIALISED STACK (upstream never checks its
  ENOSYSed `sysinfo`). JSC caps its heap at 2 x RAM, so every allocation over 8 KB failed
  ("Out of memory" at array element 1003). Now reads `/ctl/memory`; -1 on a miss (errno
  untouched; a figure that runs to the end of the read buffer is a miss too). Pinned by
  `pouch-hello-malloc`, which re-parses `/ctl/memory` itself and demands equality.
- `0035` -- found BY the 0034 pin, not by the engine: **`fscanf`/`scanf` have been broken on
  every real `FILE` since patch 0002**, and every `getc` was one syscall. 0002's read backend
  never refilled `f->buf`, so musl's "the byte just returned sits at `rpos[-1]`" invariant was
  gone and every scan pushback re-read `buf[1023]`. Raw `read`, `fgetc` and `fread` over the
  same file were all correct, which is what cleared the kernel. Restores upstream's own
  no-`readv` refill arm; `pouch-hello-fopen` gains a `scan` leg, measured RED on the unfixed
  libc first. Behaviour change: C stdio input now reads ahead, like every other libc.
- **OPEN, not fixed here: `getuid`/`geteuid`/`getgid`/`getegid`/`getppid` return the raw ENOSYS
  sentinel, `0xFFFFFFDA`.** The kernel has `SYS_GETUID`/`SYS_GETGID`; only `getpid` was ever
  wired. stratumd CONSUMES the value (its admin uid, the keyslot token gate, dataset-root
  ownership), so the fix changes the storage daemon's security behaviour and is its own chunk
  on the A-3 identity surface. Found by sweeping the class all four belong to: a syscall parked
  at the sentinel whose libc caller cannot report failure, so the program gets a wrong value.
  Every C library in B-3 and the Rust `std` crate tail will call these.

### The measured platform findings -- the list for the operator conversation

The operator, 2026-09-21: *"When you reach the need to design the kernel chunks -- mprotect,
dlopen etc., let's talk about it."* **DESIGNED 2026-09-23 -- see "The B-1
decisions" below.** The table is B-0's measurement, kept as the record: what the engine hit, in
order, and what the probe did instead.

| # | What JavaScriptCore needs | What Pouch/Thylacine does today | What the probe did | Kind |
|---|---|---|---|---|
| F1 | main-thread stack bounds | reported one page | fixed (`0033`) | libc, done |
| F2 | machine RAM size | returned stack garbage | fixed (`0034`) | libc, done |
| F3 | **aligned address-space reservation** (`tryReserveUncommittedAligned`: map size+align, then `munmap` the two slack ends) | partial `munmap` refused (whole-mapping detach only) -> `CRASH()` -> **B-1a' the range form; B-1b's aligned-reserve leg** | keeps the slack mapped; harmless because lazy reservations commit nothing, but the VA is never returned | **kernel/Pouch design** (an alignment request on attach, or partial detach) |
| F4 | **decommit** (`madvise(MADV_DONTNEED/FREE)` on the GC's freed blocks) | `madvise` = ENOSYS; WTF ignores the error, so memory is simply never returned -> **B-1b: `SYS_BURROW_DECOMMIT`** | nothing (RSS only grows) | Pouch wiring onto the existing `SYS_BURROW_DECOMMIT` -- no kernel change, but it is the P1 conversation |
| F5 | **guard pages** (`mmap(MAP_FIXED, PROT_NONE)` over the ends of a reservation) | `MAP_FIXED` refused; WTF ignores the result -> **B-1b: discard + reprotect over one's own mapping** | silently none | **kernel design** (reservation holes vs an I-12 wording change -- BROWSER-DESIGN O-1) |
| F6 | **reservations over 256 MiB** (structure heap asks 4 GiB, halves until it fits) | `BURROW_ATTACH_MAX` = 256 MiB per mapping | JSC settled at 128 MiB by itself | policy; fine for JSC, will bind Gigacage / Wasm fast memory |
| F7 | **per-thread async signal + machine context** (`SIGUSR1` for GC thread suspend, signal-based VM traps, the sampling profiler, Wasm fast-memory faults) | `sigaction` admits SIGINT/TERM/PIPE/CHLD only; no `pthread_kill`; no `ucontext` registers | polling VM traps; suspend made fatal; fault handler off. Costs nothing with one JS thread and no JIT; **matters for B-2 (JIT) and for multi-threaded JS**. **WRONG at B-0, found 2026-10-12:** one JS thread is enough -- the collector suspended the mutator itself when a stop-the-world found it without heap access, and jsc exited 127. **The GC half is closed by gcpark (2026-10-12):** a thread parks a stack image whenever it releases heap access and the scan reads it (vote 2026-10-12, `dec-2026-10-12-jsc-cooperative-scan`); no thread is suspended. Still open: the sampling profiler, signal-based VM traps and Wasm's instruction-cache reset, which need a kernel thread suspend (a separate question) | kernel/Pouch design (notes are per-Proc, fd-first) |
| F8 | a main-thread stack of several MiB (JSC asks 5) | **B-1b: 8 MiB with `AT_STACK_BASE` / `AT_STACK_SIZE`**; was a fixed 1 MiB reservation; SPARSE since LINEAGE L-4a (`exec_map_user_stack` is `burrow_create_anon_lazy`) -- I first wrote "eager" here from `exec.h`'s comment, which was stale and is corrected in the same change | JSC clamps to what it gets | raising it costs nothing at exec: a constant in `exec.h`, its mirror in pouch 0033, the prover's pin, and a higher I-32 ceiling for runaway recursion. Better still: pass the extent in auxv so libc DERIVES it instead of mirroring |
| F9 | `dlopen` | none (static only) | not needed by JSC | the operator named it; WebKit proper does not need it either (no plugins) |

### The B-1 decisions (2026-09-23; `dec-2026-09-23-memory-surface-and-loader`)

The conversation the operator asked for, held at max effort on Fable 5.1. Each vote was by blocking
question; the research behind them -- Plan 9, Fuchsia, Genode, seL4, OpenBSD, Mach, and WebKit's own
source read line by line -- is ARCH 6.5 "The permission ceiling", "Range detach", "Capacity" and
"Dynamic loading".

| # | Decision | Vote |
|---|---|---|
| 1 | the shape of the permission surface | **ceiling-bounded `burrow_protect`** (the Fuchsia / Mach shape): a mint-time `prot_max` per VMA; X never a target; a range within one mapping |
| 2 | a capability on the call, like `CAP_JIT`? | **no -- the gate is structural.** Attenuation and a bounded re-grant create no authority; a cap here would be ambient (every pthread guard needs it) or would break every threaded program |
| 3 | the one-way seal | **yes, same chunk** (`PROTECT_SEAL`; Mach `set_maximum`, not OpenBSD `mimmutable`) |
| 4 | F8 / F9 | **dlopen designed now** (rows 5-6); the stack to 8 MiB with its extent in auxv (my reading of "as well", stated to the operator and not contradicted) |
| 5 | the loader model | **L-A, dynamic Pouch**: `libc.so` is the loader; D-4's PT_INTERP rewrite lifted to native execs; `burrow_map_file` |
| 6 | what the sysroot ships | **static by default; `.so` only for runtime-loaded objects and `libc.so`** |
| 7 | the memory bar | **production-comparable, both substrates**: never refused while free memory exists; relinquished memory returns and the footprint shrinks |
| 8 | the I-32 default | **physical RAM minus a boot-sized TCB reserve**; the cap is the confinement mechanism |
| 9 | the native allocator | **`dlmalloc-rs`** over a Thylacine platform trait (alloc = lazy attach, free = detach, free_part = decommit) |
| 10 | the capacity chunk | **range detach + the charged sparse `filepages`**, both in B-1a' |
| 11 | the sequence | scripture -> **B-1a** permissions -> **B-1a'** capacity -> **B-1b** Pouch -> **B-1c** dlmalloc + witness -> **B-1d** dlopen, before B-3 |
| 12 | B-1c's large blocks (2026-09-24, `dec-2026-09-24-native-heap-large-blocks`) | **direct-map at 256 KiB and above** (C dlmalloc's own threshold, which the Rust port dropped): a block that size gets its own lazy reservation and is detached on free. Designing B-1c also showed the literal row-9 mapping leaks a VMA per trim-and-release cycle unless the platform owns its reservations, so it does (scripture's own mapping, made sound; no vote) |
| 13 | the manual's bounds test (2026-09-24) | **peak use under dlmalloc**: MANUAL-DESIGN 8.1 measures the reader under the guest's allocator, and `HEAP_BYTES` becomes its working-set bound |
| 14 | B-1d's loader shape (2026-09-24, `dec-2026-09-24-b1d-loader-shape`) | four votes, each on the recommended option: **PIE only where the loader places code** (a static program stays non-PIE `ET_EXEC`; `-pie` = a dynamic PIE, `-shared` = a `.so`, `-static-pie` refused); **`burrow_map_file` gains `addr`** as its sixth argument, read only under `BURROW_MAP_FIXED`; **PT_INTERP `/lib/libc.so`**, with `/lib` bound from the initrd; **`fdlopen` plus endowed directory handles** as the handle form (FreeBSD's `fdlopen(3)` + rtld's `LD_LIBRARY_PATH_FDS`), built at B-6 |
| 15 | `/lib` after the pivot (2026-09-24, `dec-2026-09-24-union-covered-directory`) | **Plan 9 unions**: an `MBEFORE` / `MAFTER` mount at a directory with nothing mounted on it keeps the covered directory as a member (`cmount`'s "add the old node"), so joey binds the initrd's `lib/` `MBEFORE` the disk's `/lib` and both stay visible. A file point stays a plain mount (Plan 9's `Emount` refusal is the operator's call). Rejected: an initrd-owned loader directory, the pool carrying `libc.so`, deferring to B-6. Lands as **B-1d-u**, before B-1d |
| 16 | the initrd's `lib/` (2026-09-25, `dec-2026-09-25-devramfs-directories`) | **devramfs serves directories**: `mkcpio.py` recurses and emits directory entries, and devramfs builds a static tree (each entry keeps its parent; walk, `..`, readdir and stat per directory). The initrd had been flat, so the staged `lib/` never reached it and the device witness soft-skipped while `test.sh` went green. The prover now fails closed whenever the image ships it. Rejected: one synthetic `lib/` level, binding the whole initrd root `MAFTER` the disk's `/lib` |
| 17 | the initrd's programs (2026-09-25, `dec-2026-09-25-initrd-bin-directory`) | **Programs under the initrd's `bin/`**: the root keeps only the six mount points, `bin/` and `lib/`; joey binds the initrd's `bin/` at `/bin` and resolves its pre-pivot bare names through a working directory of `/bin`, so `/bin/<name>` is one path on both sides of the pivot. Found when the tree's load refused the native `env`: the initrd root was both the pre-pivot root (with an `env` mount point since G15, 2026-06-23) and `/bin`, so `/bin/env` had been the `/env` directory for three months. Rejected: dropping `env` until a later chunk, retiring `env`, keeping the shadowing |

Measured against the bar before the vote (the reason 7-10 exist): four refusals with free memory --
the fixed 4 MiB native heap (`alloc.rs:77`), the 256 MiB default budget against a 2 GiB VM
(`proc.h:114`), the 256 MiB / 1 GiB per-reservation caps anchored to the flat uncharged `filepages`
array (`syscall.h:3203/3217`), and eager attach's contiguity (rings only; not a bar issue) -- and three
paths that keep relinquished pages: `mallocng`'s `MADV_FREE` inside a retained group (`free.c:124`,
ENOSYS today), WebKit's own decommit (same), and the native allocator (never trims). Decommit itself
already frees and uncharges (`burrow.c:1246-1266`); whole-group `munmap` already works.

What the vote did NOT cover and stays open: F7 (a thread-directed async note + register capture --
its own notes design, needed by B-2 and by multi-threaded JS); the fixed 1024-handle table (#355,
flagged, not built); PIE for Pouch binaries (decided 2026-09-24, row 14); OOM victim selection (deliberately not
built -- the reserve is the production property that matters).

Also learned, not engine findings: **the host has 8 GiB of RAM and ~15 GiB of free disk** --
JSC builds locally at `-j5`; all of WebKit will not, and belongs on the GCP builder (the Clade
precedent). `ut` does not reset `$errstr` after a success, which cost this run an hour (see
the journal). A 60 MB binary fetched with the native `curl` into an encrypted home execs fine.

### Where B-0 stands (2026-09-22)

The working branch is `browser-b0`; the landed history is the nine commits in the table above.
`docs/JOURNAL.md` (2026-09-21 and its addenda 1-7) carries the story; `vault/record/` carries the
per-round evidence; this is the ledger.

- **Ten audit rounds.** Pouch/libc 1-4, the shed 1-3, the B-0 self round, poll 5-7. Every P0/P1/P2 is
  fixed or tracked with a queue item; nothing was closed silently. Rounds 4 onward ran on Opus 5 (the
  Fable fallback with the same-family preamble, per CLAUDE.md: a round that finishes is closed, and a
  round is never skipped for want of Fable). Round 7's three P2s were all failures of VERIFICATION
  rather than of the mechanism, which is the part worth carrying forward:
  a spec property entailed by the behaviour it was written to exclude (`fnd-b0poll-r7-f2`), tests that
  could not witness the window they were named for (`fnd-b0poll-r7-f3`), and a latency claim resting
  on an unbounded walk (`fnd-b0poll-r7-f1`, now `seam-poll-hooks-per-list`).
- **Every new test rode a RED-before** on a kernel with its own fix reverted
  (`work/b0/red3/kernel-sab2.py`). Three of those sabotages PASSED at some point and each was a real
  finding, not a formality: the deadline sabotage (the test asserted the result, not the wake), the
  c2s-drain sabotage (same shape), and `noisb` -- which is kept in the script as a labelled
  NON-discriminating control, because the `isb` widens the unmask window and cannot be witnessed here.

- **DECIDED 2026-09-23 (was owed as a conversation): the F3-F9 kernel design** -- eleven votes in
  "The B-1 decisions" above; the scripture is ARCH 6.5. Still owed as conversations: the
  small-integer socket fd redesign; unlink-while-open; and F7 (per-thread signals).
- **DECIDED 2026-09-22 ("point now, model next"), was owed:** syscalls run IRQ-masked end to end, so a
  noise-driven wait held its CPU's interrupts. poll now crosses a PREEMPTION POINT each re-loop
  (`sched_preempt_point`; ARCH 23.3, `specs/poll_cpu.tla` checks the CPU-level claim). Scheduled next,
  BEFORE the F3-F9 kernel work and it deletes the point: build ARCH 8.1 as written -- syscall bodies
  with interrupts ON, still non-preemptible. The Phase-0 deferral that was never executed (ROADMAP's
  "Kernel preemption" item never reached a status doc).
- **OPEN from poll round 7 (F1), tracked here because nothing else owns it:** nothing caps hooks on one
  `poll_waiter_list` (64 per call x `PROC_THREAD_MAX` x Procs), so a producer's `poll_waiter_list_wake`
  walk and the poller's per-pass unregister walks are O(attacker-scaled) and IRQ-masked -- and the
  producer's walk crosses no preemption point at all. The point bounds the NUMBER of masked spans, not
  the length of one. Fixes: the per-endpoint/event-keyed lists of round-4 F8, a per-walk wake cap with
  the remainder deferred, and an I-32 axis capping hooks per list.
- A real benchmark on `jsc`: SunSpider 1.0.2 runs in `ls-jsc` since B-2c, with the JIT and denied (23 of
  its 26 tests check their own result). test262: not started.

## ARCH 8.1 -- the kernel chunk that precedes F3-F9 (BUILT 2026-09-22, branch `arch81`)

Not a browser chunk, but sequenced here because the operator put it before the
browser arc's kernel work and because B-0's audit is what surfaced the defect
it repairs. Seventeen commits off `main` @`ca1c7030`; tip `ce802b56`.

**Syscall bodies now run with interrupts ON and are still non-preemptible** --
ARCH 8.1's line as written, which Phase 0 deferred and P3-Ec accidentally built
as "interrupts off" instead. `Thread.in_syscall` gates `preempt_check_irq`;
`syscall_dispatch` is a wrapper that unmasks for the body and re-masks
unconditionally before the EL0-return tail, so the unmask cannot leak into the
KERNEL_EXIT eret window (#713).

What it means for the browser arc: **poll's preemption point is deleted**
(`b7132455`), and with it `specs/poll_cpu.tla`. `pipe_block_locked` and
`chan_role_acquire`, which had the same masked-loop shape and no point, are
covered without needing one. The B-0 residue item "any other masked loop"
(r5 F1's tail) is closed by construction rather than by a sweep.

Measured, and one number is a finding in its own right: the Linux-phenotype
syscall path was at **86% of the 16 KiB kernel stack** before this chunk,
because `viv_tier2`'s switch unioned getdents64's 4.6 KiB of staging into every
phenotype syscall's frame. Fixed (`e7c83ec6`); worst case is now 75.5% WITH the
new IRQ frame.

**Audit round 1 closed 2026-09-22: 0 P0 / 1 P1 / 1 P2 / 6 P3, all fixed**
(`dc77a4b0` + `ce802b56`). An **OPUS FALLBACK** round -- Fable was out of
credits and the rule is never to skip a round for want of it -- so the
family-diversity axis was forfeited and context independence was not; note the
tier when weighing it. The prime target (a lock-free read-modify-write on state
an IRQ handler also writes -- the class the chunk's lock sweep did NOT cover)
came back **clean**.

The P1 was a false claim in ARCH 8.12 itself: it said five latent single-CPU
hangs were fixed unlooked-for, and `loom_free`'s spin on a KTHREAD's exit flag
is not one of them -- `in_syscall` refuses the switch that would run the
kthread. Servicing an interrupt is not scheduling a thread. Scripture
corrected; the defect was left **OPEN, pre-existing, and tracked**, and is now
**CLOSED** (below). The P2 was an
unprivileged masked-window DoS in `/ctl/kstack`, an instrument this chunk had
added two commits earlier -- now `CAP_HOSTOWNER`-gated with a budgeted scan.

| bar | state |
|---|---|
| suite @tip `ce802b56` | **1616/1616 PASS** |
| poll spec gate | ALL CFGS AS CLAIMED (4 clean + 7 buggy) |
| `syscall_irqs` gate | 8 cfgs on their named verdicts, clean at 18 states; the tail-check sabotage now caught (it was NOT, before the close) |
| SMP gate @`dd0e9ce1` | **PASS -- 40/40 boots, 0 corruption** (default/ubsan x smp4/smp8) |
| SMP gate @close `40261a8c` | **PASS -- 40/40 boots, 0 corruption** (default/ubsan x smp4/smp8). This gate matters more than usual here: #713 was 3-13% of boots and NEVER at `-smp 1`, so the HVF suite is structurally blind to the hazard this chunk sits closest to. |
| `tools/test-fault.sh` | **8 PASS / 0 FAIL of 8** -- all three kernel-stack GUARD variants fire (`kstack_overflow`, `secondary_stack_guard`, `bootcpu_idle_guard`), plus `recursive_kernel_fault` and `el1_sync_runaway`, the nested-exception cases this chunk makes more reachable. Added to this chunk's bar MID-RUN: the chunk deepens the kernel stack and this is the only runtime witness that an overflow FAULTS into a no-access guard rather than corrupting its neighbour. A bar that omits the one gate aimed at the hazard the change creates is a bar that verifies around it. |
| kstack runtime witness | **peak=10448 of 16384 = 63.8%** on a default boot, now printed every boot |
| interactive fleet @`40261a8c` | **PASS -- 55/77, 0 FAIL** (22 SKIP = absent optional host artifacts + the documented ci-vs-halcyon image split, neither a guest result nor coverage). The ~15 scenarios that parse boot output all pass, which is the check that mattered: this chunk adds a `boot-kstack:` line before the banner. |

### The P1's own close: the loom join, and the gate row it bought (2026-09-22)

Fixed on the operator's ratified sequencing (the loom fix first, then identity).
`loom_free` now BLOCKS on a new `Loom.sqpoll_join` Rendez that the kthread's
terminal wakes after its `state=EXITING` + `sqpoll_exited` release stores, in
the same masked window -- so a joiner that observes the flag observes EXITING,
which is what `thread_free`'s not-RUNNING gate needs.

**It was not latent.** `usr/loom-smoke`, which joey spawns on every boot, has
carried an EL0 SQPOLL consumer since `15796866` (2026-09-03), so every `-smp 1`
boot for 19 days hung at its exit. One-variable control:

| | pre-fix `-smp 1` | post-fix `-smp 1` |
|---|---|---|
| last log line | `loom-smoke: PASS`, then silence | `joey: /loom-smoke reaped status=0` |
| boot banner | **never** (120 s) | present |
| suite | never completed | **1616/1616**, 5/5 boots |

**Nothing could see it**, and that bought the durable part: every boot gate ran
four or eight CPUs, so the one configuration where a thread spinning on another
THREAD's write cannot be rescued by a peer was the one configuration nothing
booted. `default-smp1` is now `ci-smp-gate.sh`'s first row. A peer CPU is a
rescue mechanism as well as extra concurrency, and a hazard a rescue mechanism
hides is one the matrix can no longer observe.

## B-6 engine review (2026-12-29, local branch `b6-engine`)

Each part below was written before its checks had run and calls them pending. They were made before the landing: the row of B-6 in the table of phases has their result.

Patch 0013 now includes the sixth review's corrections to site grants, worker ownership, cache partitioning, history and in-memory storage accounting.
At `f9c1e724f`, applying the regenerated patch to the B-5 fork base `14deafb0b6` reproduced the overlay tree `6b318322e6`. Main reported four clean builds and green baselines in run 52492488627.
Two end-to-end cases remain with Main.

- The provisional address test (24) checks whether a website can replace the displayed address with a local file path while a page loads. It still passed with one check removed. By reading the code, Main found that a second check enforces the same restriction. That explanation still needs a run.
- The navigation preload test (127) must show that only the process running the service worker asked about a page can take the preloaded response. The isolated checks below cover the decision only.

Walk `fills-names` checks name accounting and the state after refusal using Cache Storage. Its script passed with a test double that charges bytes and rejected six wrong outcomes.
The engine and `placetest.cpp` now share `WorkerOwnership.h`. All 11 compile-time assertions passed with GCC 14.2 on ARM64 using stand-in connections and site lists.
They check the decisions in isolation. Main reviewed the callers and test expectations through `1e704ff4f`. In [run 52520682856](https://github.com/apology-is-policy/thylacine/actions/runs/52520682856) Main confirmed that all four builds compiled and all 153 walks passed, including `fills-names`.
The job failed because test 24 missed its fault. The other 152 negative cases detected theirs. A negative run for cache names remains with Main.

**Navigation identifiers (review follow-up).** A host that is itself a public suffix and a site below it must have distinct registrable domains whichever address the browser started with.
The previous comparison treated them as one site in one direction. `NavigationIdentifierPolicy.h` now compares both registrable domains for equality.
A standalone ARM64 check with substitute URL objects and libpsl 0.21.2 reproduced the error in one of 17 cases. All 17 passed after the change.
Main reviewed `1260c30ee` and tagged the matching WebKit tree `00e0dc513d` as `b6-review7`. Review round 7 returned on December 29.

**Engine verification.** [Run 52527157897](https://github.com/apology-is-policy/thylacine/actions/runs/52527157897) compiled the 11 worker assertions and passed all 17 navigation cases with WebCore's URL handling (`PLACE ok navigation: 0 wrong answers`).
The four build logs contain no compiler errors. WALK, TAKEN, LITTER, KEEP, STORE, PLACE and CONFINE reported zero baseline failures. All 153 walks passed.
The negative suite detected 152 cases and missed the provisional address case (24), as in run 52520682856. The overall job therefore failed.
This run covered the Linux engine. Target-image verification and integration are still pending.

**Self-review.** The worker check holds the connection during comparison. The navigation check borrows its inputs only for the call and clears both the number and navigation reference on refusal.
I checked the patch against the generated sources and the changed call sites against the two decision tables. Neither table exercises a complete cross-process navigation.

**Worker hosts.** A shared worker needs a website on top. The browser tries an eligible page process first.
There are four places per pool for workers that need their own process. Both servers make at most one retry per unanswered start.
Five new compile-time cases in `placetest.cpp` cover selection of shared workers waiting for a host.
Self-review traced the pending key through both asynchronous replies, the lifetime of the detached work and the accounting on process exit.
Applying 0013 to the B-5 base reproduced the generated source tree.

**Origins and HTTP cache.** Main reviewed the worker engine changes at `2ef249712`. Website origins now round-trip through the URL parser.
The 27 new PLACE rows include a trailing dot, which the URL parser keeps, and explicit default ports, which it drops.
The `remembers` walk now asks one website to clear its HTTP cache, revisits a second website, then rechecks both the miss and the next hit on the first site.
The fixture returned the expected counter and header in memory. Shell syntax, patch application and overlay comparison passed.
Self-review followed the two worker registration sources and the single-origin cache deletion path.

**Message ports and retained storage.** Main reviewed the origin and cache changes at `1a9809f42` and updated the test harness at `23f80951b`.
The service worker paths for immediate and queued messages now share the same port delivery function.
The linked registry table checks sender release, recipient claims, duplicate transfers and channel cleanup.
`greeted` answers through a port sent before the navigation response. `shared-counter` tests two windows and a second script with a different embedder policy.
`remembers` also loads a numbered HTML document as a main page. The quota walks require a working small index before large indexes are refused
and check the exception and count for both long URLs and long integrity strings.

The local HTTP fixture checks passed. Node ran the worker greeting over a real message channel with a stand-in client.
The counter, index and cache scripts passed with test doubles. These checks cover the test logic only. Self-review followed the two port delivery paths,
both manager removal paths and store shutdown. The generated tree and patch agree.
Main's review of `b65a0db9d` caught a construction error before the engine run. The quota table now uses a default-constructible value for empty buckets.
I checked the map's empty-value traits, insertion and return by strong reference.

**Linux engine round 168.** Main reviewed `069eb1989`. [Run 52541854002](https://github.com/apology-is-policy/thylacine/actions/runs/52541854002)
compiled all four builds, including the worker assertions. TAKEN, LITTER, KEEP, STORE, PLACE and CONFINE passed. The linked port, website and navigation tables had zero wrong answers.
155 of 156 walks passed, including `greeted`, `shared-counter`, `fills-cache` and `fills-integrity`. The main page checks in `remembers` passed,
but the first site still saw its original count after clearing the cache. The job failed. The negative suite reported 149 passes and four failures.
Two involved the same cache walk (0 and 135). The index test missed case 129 and case 24 remains open.

**Site names.** The curl port now uses the same suffix rules for hosts with and without a final DNS dot, keeping that dot in the site name.
The new PLACE table pairs the two spellings for single-label, multi-label and private suffixes. It also checks the bare suffix and direct lookup.
I checked the callers, string lifetimes, cache keys and empty results. Main reviewed the draft and caller list. Applying the patch to B-5 reproduced
the generated source tree. The linked site table and target verification are pending.

**Cache and index follow-up.** The HTTP cache now includes queued responses when clearing a site and orders writes with removal.
`remembers` covers both a delayed clear and an immediate one after reading a fresh response. `fills-index` checks a small index first,
then requests a single large index over 36 records to measure its keys in one operation.
Self-review covered the selected directory, decoded key, header lifetime, pending queue, active write and completion order.
The HTTP fixture and shell syntax passed. Node checked the 24-step history and scripts with a simulated cache, and the index test with a stand-in database.
Patch application reproduced the generated source. Main reviewed `d205f2c6a` and `fbe6a5a77`.

[Round 169](https://github.com/apology-is-policy/thylacine/actions/runs/52551125903) stopped at compile time. The snapshot map's 216-byte entry exceeded
WebKit's 150-byte limit. No tests ran. Each entry now owns the header record by unique pointer. I checked the constructor, move into the handler,
borrow during delivery and destruction on the main loop. The Linux rerun and target verification are pending.

[Round 170](https://github.com/apology-is-policy/thylacine/actions/runs/52553571808) compiled all four builds. All 156 walks passed.
In `remembers` the first site saw counts 3 and 5 after the two clears and the other kept 2. PLACE disagreed on the IPv6 expectation.
The negative suite passed 151 of 153 checks. The corrected tests use `::1` for direct lookup and `[::1]` in a URL.
The index walk waits for the lookup transaction to complete and checks the upgrade transaction's error by name with 20 records and four indexes.

Main reviewed the test changes in `db5df9e49`. [Round 171](https://github.com/apology-is-policy/thylacine/actions/runs/52562196192)
compiled all four builds. All seven baseline suites passed, including PLACE and 156 walks. The index walk reported
`small found, large QuotaExceededError`. The separate negative suite passed 152 of 153 checks. Case 24 remains open with Main.

**Worker lifetimes.** A service worker can retry activation when a page returns. An interrupted installation finishes against its own job.
An unused host starts its idle check even if it arrived after the page left. Self-review covered callback order, worker and registration identity,
the lifetime of the weak timer targets and the boundary between active installations and idle hosts.
Seven new walks cover local cache use, a sandboxed page, idle shared and installing workers, a named localhost, deferred activation with four dedicated hosts,
and another installation after the host leaves. Their 44 steps expanded in the shell. The fixture and JavaScript checks passed with stand-ins.
The generated patch reproduced the source tree. The new walks still need a Linux engine run. Target verification is pending.

**Cache Storage sizes.** Open indexes and cache names count toward site memory with both disk and memory stores.
Varying header names and values count in each retained copy, with at most 256 names per record. A replacement keeps the larger of the incoming and retained sizes.
I checked the order of the read, quota grant, recheck, index publication and write, plus error delivery to all pending opens.
Main's review led to separate name listing and index admission, and ordered cache changes with a limit of 16 waiting operations.
`saves-together` tests eight replacements and another eight with an intervening delete. `stores-vary` also deletes a cache by name after restart.
The PLACE table counts names and values. The new `fills-vary` and `stores-vary` walks check the boundary, absence after refusal and reopening after a network restart.
Shell syntax passed. The scripts distinguished 256 from the adjacent limits using a stand-in store. The patch reproduced the generated source tree.
The linked table, the browser walks and target verification are pending.

**Overlapping HTTP cache clears.** Each partition has one active pass and one waiting batch. Each request keeps its original scope.
General walks include buffered headers. User clears drop matching queued writes and follow the active write. The curl task follows the accepted request's partition.
Self-review covered origin selection, reentrant completion, queue ordering, the mapping lifetime and header range.
The `clears-together` fixture and 11-step script passed with a stand-in cache. Four requests finished and the other site kept its count.
The generated patch reproduced the source tree. Engine and target verification are pending.

**Linux round 172 and cache reloads.** Run `52571903478` at `f1228fda2` built all four configurations. The six other baseline suites passed,
including PLACE. Of 168 walks, 165 passed, including all 12 runs of the new walks. Both `stores` runs and `stores-framed` reported a cache error.
The separate negative suite passed 147 of 153 checks. Five depend on these baselines. Case 24 remains with Main.

On last release the in-memory cache now gives up its records together with their index. Its next user starts empty and can save the same address.
Disk caches retain their files. Self-review covered the last reference, size accounting, the active change and its generation during reopen,
and completion of pending opens during destruction. The `stores.html` script reproduced the observed write error with a stand-in store.
The new `reopens-cache` walk passed two reloads with the corrected stand-in and distinguished missing and stale readbacks.
Shell syntax, patch replay and the comparison of other platforms' code passed. Linux verification of the fix and target verification are pending.

**Linux round 173.** Main reviewed `7768b6d9b`. The engine tree for `b6-review9` matches the regenerated patch.
Run `52581703789` completed both engine and both walk builds. All seven baseline suites passed. All 170 walks passed, including
both `stores` runs and `stores-framed`. In both modes `reopens-cache` found only session storage, local storage and the database
after each reload, then read the new response and its replacement (`one then again`). The separate negative suite passed
152 of 153 checks. Case 24 remains with Main and the overall job failed. Target verification is pending.

**Cache requests.** Self-review covered URL handling in `cacheStorageRetrieveRecords`, `cacheStorageRemoveRecords` and
`cacheStoragePutRecords`, and both the index match and store result in `queryCaches`. An all-records request still accepts a null URL.
`idle-shared` now observes the live host before the page leaves.
`leaves-shared` retains departure during startup. The shell checks and patch replay passed. Linux and target verification are pending.

**Installation after the requester leaves.** Only a job already assigned to the starting or installing worker continues.
Self-review covered loss of the connection or requesting worker, queue and worker identity, one install event, host loss and the original deadline.
`installs-without-page` closes the requesting process and waits for activation in the older window. In `updates-without-page` a worker requests its own update.
The page leaves for 25 seconds and asks the new version for an answer on return. The 13 steps expanded in the shell.
The server scripts and JavaScript checks passed with stand-in clients and timers. Patch replay and comparison of other platforms' code passed.
Linux and target verification are pending.

**Disk cache queues and cache names.** Each disk cache uses one of four process-wide serial queues, as do background fetch stores.
Self-review covered ordering across a reopen, callback queue ownership, the path from listing background fetches to store creation and the two salt files.
The 1024-name limit applies to new names. The `many-caches` script checked listing, reopening, refusal and replacement with stand-in stores.
It passed at 1024 and distinguished both adjacent limits. Shell syntax, patch replay and the comparison of other platforms' code passed.
Linux and target verification are pending.

**Cache changes in transit.** A process holds a reference through each change and queues later changes for that cache.
The site has a separate allowance for changes in the network process. Self-review covered worker transfer, lock scope, old replies after disconnect,
waiting versus active charges, synchronous completion, and references returning before idle close. Removing a name leaves live handles counted.
The `saves-forty`, `saves-before-leaving` and `many-caches` scripts passed with stand-ins and distinguished missing bodies and early release.
The Linux driver measures thread growth across 1024 opens. Patch replay and comparison of other platforms' code passed.
Linux thread counts, engine runs and target verification are pending.

**Review of in-flight changes.** Main's review changed input accounting from the site to each connection. A large save in one process
leaves another process's allowance available. Input is charged once until completion. Replacements use the preceding request without its response body.
Self-review covered the ordinary full read, header identity and bounds, completion after disconnect and the interval between an open reply and its reference.
The storage lock now spans that interval. Patch replay and comparison of other platforms' code passed. Linux and target verification are pending.

**Cache size and retry checks.** Cache sizes now arrive one at a time as numbers. Disk index reads stop at the available memory.
A refusal reuses the measured room briefly. Cache releases allow an immediate retry. Last release also removes the empty connection list.
Self-review covered removal during a count, outstanding replies, memory stores at origin retirement and the second check before publishing an index.
`fills-disk-index` checks the limit and a save after deletion. `reuses-cache-name` checks the old and new handles after a delete and open in one turn.
Patch replay, comparison of other platforms' code and shell syntax passed. Linux and target verification are pending.

**Network restarts and cache recovery.** Dedicated hosts release shared workers when their network process stops. A declined connection releases its unused host.
Main reviewed the cache scans and requested that the measured room also cover an index that stops early. Both paths now reuse the count for the same interval.
Self-review covered store identity during an explicit stop, pool changes during shutdown, duplicate replies and the test profile boundary.
`restarts-shared` checks the host count on both sides of a network stop. `repairs-cache` replaces a shortened body between browser starts.
Patch replay, comparison of other platforms' code, shell syntax and stand-in checks passed. The fixture refused to change a different body.
Linux engine and target runs are pending.

**Linux round 174 (52600094684).** Compilation stopped in `WebCacheStorageConnection::batchDeleteOperation`.
The queued lambda owns its query options by value and needs the complete definition. Added the direct WebCore include inside the port guard.
Self-review and patch replay confirmed this one-line engine change. Runtime checks await the next build.

**Linux round 175 (52601622126).** Main reviewed the include fix at `d58150fdd`. The tree of `b6-review10a` matches the regenerated patch.
Both engine builds and both walk builds completed. All seven baseline suites passed, including 183 of 183 walks.
Installation and update finished after the requester left. The shared worker host count went from one to zero across a network restart.
At 1024 caches the network process went from 7 to 7 threads in memory and 10 to 14 on disk.
Both modes read back all 40 saves and kept the old and new handles separate after reusing a name.
The next page read all eight saves. On disk, 31 long addresses fit. After the next save was refused, deleting one let that save succeed.
A shortened body gave a miss on the second start and its replacement was readable.
The separate negative suite passed 166 of 172 checks, including case 24. Cases 138, 141, 142, 144, 148 and 150 remain with Main.
The overall job failed. Target verification is pending.

**Replacing external cache bodies.** Disk writes retire the old name before creating the next body or switching to an inline response.
Self-review covered file ownership, queue order and short writes. A private mapping on the development Mac retained all old bytes across both changes.
`reads-during-save` checks twelve complete responses and the network process identity. `saves-inline` checks the value and the absence of a body file.
Patch replay, other-platform comparison, shell syntax and stand-in checks passed. Linux engine and target checks are pending.

**Cache lifetime and partial saves.** Retired names now survive in-progress opens and changes. Storage reset separates old size replies from the next count.
A disk replacement can use the live index when its header is missing. A failed batch returns the positions of individual errors.
Self-review covered credit, partial writes, callback lifetime, repeated references and quota manager teardown.
`opens-while-removed` exercises two windows. `leaves-during-start` and `leaves-before-reply` exercise requester departure during script startup and before promise settlement.
Patch replay, other-platform comparison, shell and server syntax and stand-ins for both open orders and both registration steps passed.
Linux engine and target checks are pending.

**Cache reads across origins.** Each origin sends one cache read at a time to the shared queues. A waiting read holds only the request.
The page process queues additional reads after 64 in flight or its byte allowance. Changes use their own allowance and keep per-cache order.
Self-review covered independent accounting, progress for a large request, connection loss, removed handles, synchronous replies, internal lookups and reset.
`reads-beside` checks 3200 reads and a second site's response. Stand-ins verified the startup signal and distinguished a missing answer and both sides of the time limit.
The timing claim awaits the Linux run. Patch replay, comparison of other platforms' code and shell and fixture syntax passed. Target checks are pending.

**Stored Blob times and worker cache replies (December 30).** Patch 0009 now converts file times directly to the whole system second.
This addresses S29-807, where the second run could fail to read a saved Blob. Patches 0010 through 0013 replayed unchanged over that edit.
The worker can start cache requests on an established connection and receive replies while its host page is busy.
Self-review covered concurrent sends, per-cache order, closure after reservation, the last reference, late replies and a stopped worker.
Patch replay and comparison of the other platforms' code passed. The repeated Blob read and the busy-page check await runtime verification.

**Reads across frames.** A site's origin managers now take turns on the same queue, including the first disk scan for an open or a change.
A lookup that needs to open a cache uses its existing turn. `Cache.keys()` uses the header path and leaves separate body files unopened.
Self-review covered shared quota keys, closure, removed names, an active scan across reset, nested opens, inline replies and release of the final turn.
Patch replay and comparison of the other platforms' code passed. Linux and target checks are pending. A single read can still cover an entire cache.

**Outstanding opens.** A connection can have up to 64 MiB of cache opens waiting or in progress, counting 256 bytes and the name per request.
Self-review followed the charge through early replies, a scan shared by several opens, a cancelled wait and a reset during the scan.
Patch replay and comparison of the other platforms' code passed. Linux and target checks are pending.

**Failed saves and disk cleanup.** The initial cleanup released the index entry and charge for every failed write. The replacement rule below supersedes that behavior.
The disk queue attempts to remove both files. Complete scans check for unused separate bodies. Cache removal includes unreadable entries.
A filesystem that refuses deletion can still leave files behind. The design records lookup timing and the need to retry a save when an open delays space recovery.
Self-review covered partial batches, resets, incomplete directory listings, failed opens and unlinks, and removal with or without a loaded index.
Stand-ins passed 15,120 directory order and mode cases, two partial listings and 216 batch accounting cases.
Patch replay and comparison of the other platforms' code passed. Linux and target checks are pending.

**Test-only storage operations (December 30).** The port requires `AllowTestOnlyIPC` to clear or inspect the cache representation or reset the quota update for testing.
Self-review covered both storage and web-process network message lists. WebKit's message parser confirmed the two annotation changes.
The patch replay passed. Runtime verification of this change is pending.

**Publishing the cache list.** A complete sibling file replaces the list by rename. Removing the last name writes a count of zero so clearing site data still finds a cache held by a page.
Self-review covered absence, incomplete reads, malformed counts and names, trailing data, short writes, failed flush or rename and both callers' error paths.
Patch replay and comparison of the other platforms' code passed. Linux and target checks are pending.

**Retiring unlisted disk caches.** The first successful cache-list read schedules one removal per unlisted cache UUID on its existing disk queue.
Self-review covered partial lists, names without directories, repeated names across partitions, non-directory entries, a second manager and memory storage.
Removals share the four disk queues. There is no separate per-site limit for cleanup. Only the listed names enter the first count.
Patch replay and comparison of the other platforms' code passed. Linux and target checks are pending.

**Settling a batch of cache writes.** A replacement that fails while the record file may remain restores its previous index entry.
Each position has a distinct key. The disk charge covers the larger size until completion, and the previous index remains counted.
Self-review covered repeated matches, a queued deletion, a reset, a smaller replacement, mixed results and the synchronous memory store.
Patch replay and comparison of the other platforms' code passed. Linux and target checks are pending.

**Measuring caches.** Each disk scan for the initial size takes one turn in the site's read queue.
Self-review covered removal before and during a turn, reset, connection loss, an intervening open and a save waiting for space.
Patch replay and comparison of the other platforms' code passed. Linux and target checks are pending.

**Request sites.** One site comparison covers the network task, redirects and downloads on Thylacine.
Self-review covered sibling hosts, public suffixes, both directions and addresses without hosts.
Added compile-time checks and WebCore URL cases in `placetest.cpp`. Patch replay and comparison of the other platforms' code passed.
Compilation, Linux and target checks are pending.

**Main-page HTTPS upgrades.** An upgrade lookup requires the current request and first party to have hosts in the same site.
Self-review traced a main-frame redirect through the document loader, the network loader and the replacement curl request, plus standalone downloads and preconnects.
Added compile-time and WebCore URL checks. Patch replay and comparison of the other platforms' code passed. Compilation, Linux and target checks are pending.

**First navigation question.** A browser request keeps its number and its contents through the first policy decision, including a change of process.
Self-review followed the main frame and process checks, the address passed to the window, the stored navigation and the request sent to a new process.
The linked test now uses WebCore requests for bodies, headers, parsed URLs, direct loads, upgrades, exceptions and subsequent questions.
Patch replay and comparison of the other platforms' code passed. Compilation, Linux and target checks are pending.

**Local file approval.** The asynchronous policy reply checks the asking process's place before recording a file approval.
Self-review traced a fresh file load, navigation within the same directory, history and transfer to a new process.
Patch replay and comparison of the other platforms' code passed. Linux and target checks are pending.

**Main-page request fields.** A process change skips the usual setup for a continuing request. The browser now supplies the main-page flag
and first party after an HTTP upgrade or direct web load. The first question also clears four fields specific to page actions, even on an equal request.
Self-review traced the frame loader, policy client and process change. The request table covers all three site dispositions, bodies, upgrades,
equal requests, later fragments and page actions. The design records the space needed to replace the cache list.
Patch replay and comparison with the port header passed. Compilation, Linux and target checks are pending.

**First questions for browser loads.** History, reload, local files and supplied content now clear the same four page action fields as direct browser loads.
Their requests retain their existing handling. Self-review traced page navigation creation, same-document actions and a window opened by a page.
The navigation table checks the fields and request preservation for those paths, later questions and redirects.
Patch replay and comparison with the port header passed. Compilation, Linux and target checks are pending.

**Entropy at child startup.** On Thylacine the first page in `ls-webkit` stopped at the `RandomDevice` assertion during VM creation.
The launcher had cleared all capabilities. Its spawn mask now passes only `CAP_CSPRNG_READ` to each child for JavaScriptCore and OpenSSL.
Self-review traced the mask from login through Pouch to the kernel and checked that a failed `getentropy` still ends the process.
Patch replay passed. The device probe for both children and the page rerun are pending.

**Window integration.** Patch 0014 applies directly after 0013 on the U11 engine. Replaying the previous window patch with a three-way merge
and regenerating it from the window sources produced identical trees across all 27 files. The sparse checkout includes the cache and window sources.
Self-review checked the Boosty build inputs, the `pagepaint` link and the process and window contracts. The combined build and runtime tests are pending.

**Background links.** The window used to pass the page's request straight to the new tab. Patch 0014 now copies an eligible link against
the committed page before the tab answers the policy listener. Only a GET without a body qualifies. A different or missing site always marks the copy cross-site.
Self-review traced the retained copy through `Window::openBehind` to `Tab::load` and the separate local file path.
Patch replay passed. Linux and device checks are pending.

**Tabs integration.** Replayed patch 0014 over U11 and regenerated 0015 on the resulting window tree.
The dedicated worker count stays in 0013. Patch 0015 supplies the account size and excludes dedicated workers
from the page count. Source review checked the link copy before the policy reply, opening and closing tabs,
notices and the program path. Build, device behaviour and the combined tabs tests remain to be verified.

**History measurement.** Patch 0016 adds a read-only estimate for the paper screen's `count` step.
It compares the entries taken together with their separate sum and reports what outstanding loads add.
Self-review traced child ownership, saved trees, shared strings and the extra navigation references.
Patch replay passed. Actual measurements and the choice of a memory target are pending.

**Confined roots (vote 247, 2026-12-31).** On the device a child born without a root saw only the first member of a joined directory
after taking the directory as its root. Pages lost system fonts and the network process lost the certificate bundle.
Patch 0013 now requests confinement together with the selected root. The browser prepares the network tree first and reserves it from local page reads.
Self-review traced the parent descriptor through spawn, the fixed profile, temporary cleanup, network restarts and the child entry points.
The 16-patch replay produced identical trees with the launcher changes applied first or last over the old engine. All 21 PagePaint input checks passed.
C++ stand-ins checked refused roots, each failed mount, retries, private and persistent profiles, and the paths reserved from local reads.
These checks do not run the native calls. Pouch 0090, kernel support, audit, Linux runs and device evidence are with Main.
The native probe must compare actual font and certificate bytes with the shell's view and check each role's descriptors.
The earlier Linux engine round 196 covered E1 and E2 before this change.

**Window history (round 7, 2026-12-31).** With an image pending, entering the same address again could save a form over
an earlier visit. Patch 0014 now keeps the outgoing entry until the next document arrives. A vanished history entry
also used to send its address as direct input. The window now retains a request with an unknown source for that fallback.
Self-review covered same-document steps, child frames, the cached restore path, the lifetime of the outgoing entry and
transfer to another tab. Both patch series replayed. C++ checks with stand-ins covered repeated entry changes, an expired
entry, web and file retries and a tab closing before or after fallback. Browser and device runs remain with Main.

**Window reload (W18, 2026-12-31).** Main's Linux round 200 passed `words-twice` and `forward-told` for W16 and W17.
In `behind-reload` the first request for a link said `cross-site`. After the page process ended, Ctrl+R said `none`.
Live reload also assumed direct input. Patch 0014 now records the Fetch Metadata site and SameSite cookie decision on
the committed visit. Ctrl+R, Back, Forward and a replacement tab can reuse them.
Self-review covered the source frame, redirects, process changes, cached documents, same-document entries, stopped
loads and files. Both patch series replayed. WebKit generated the IPC code. Focused C++ checks with stand-ins
covered the visit rules, main resource scope and tab retries. Main has the browser and device runs.

**Window reload review (W18-F1 and F2, 2026-12-31).** Main found that reload could lose a site's own tab origin
or treat a typed address moved to a sibling host as cross-site. Either could withhold a strict cookie. Patch 0014 now
checks the frame in its source page and saves the decision before handing a new process the load. A typed address
stays direct within its registrable domain. A link's Fetch Metadata site takes the scheme into account separately.
The committed request can still restrict cookies. Self-review and C++ checks with stand-ins covered both opener paths,
a disappearing opener, identity mismatches, changes of host, port and scheme, and an intervening unrelated site.
Main reviewed the corrections at `7f4faac6d` with no further findings. Patch 0015 keeps the opening decision
when transferring a form's files to the new page. Patch 0016 counts the
destination origin strings retained by visits in both history entries and pending navigations. Self-review checked
the order of the file handoff and string ownership. All 16 patches replayed. Nineteen C++ counter checks with
stand-ins covered shared storage, distinct strings with equal text and loads that outlive a history entry.
Browser and device checks remain with Main.

**Window redirects (W19, 2026-12-31).** Main's Linux round 203 caught a first-load error in `behind-reload-round`.
A link left its site and returned. The next process saw matching endpoints and reported `same-origin`.
Patch 0014 now carries the browser's record of intervening sites across a process change. Curl also keeps the
previous hop's SameSite restriction during a top-level load. A typed address still reports `none` on its first load.
Self-review covered ordinary clicks, links opened behind, unknown visits and saved reloads. Focused C++ checks
with stand-ins reproduced the old result and checked both continuation paths, including 144 Fetch Metadata and
48 cookie combinations. WebKit generated the IPC code. The window and tabs series replayed. Main has the browser
and device checks.

**Window redirect review (W19-F1, 2026-12-31).** Main found that a frame or image could regain SameSite
cookie status when a redirect returned it to its original site. Curl checked the previous request only for a
top-level load. Patch 0014 now checks it on every redirect. Self-review traced the request copy and WebCore's
comparison with the original address. C++ checks with stand-ins reproduced the old result and passed 120 Curl
cases and 144 two-hop chains. Both patch series replayed. Browser and device checks remain with Main.

**File questions (T9, 2026-12-31).** The second tabs review found a crash on closing a tab after a download
failed before its question. A page closing itself could also discard a pending file. The window now moves pending
files and their questions together, cancels refused downloads and counts waits per page. Self-review traced loss,
duplicate callbacks, tab replacement and silence. Focused checks used stand-ins. Main has the browser runs.

**Input behind a paste (T10, 2026-12-31).** The second tabs review found that an early key could answer a
later question. The window now checks the time of input and the recipients of waiting input. It also bounds
the life and placement of lists, checks presses as well as releases and keeps browser controls available.
Self-review covered focus changes, held buttons and queue order. Browser and device runs remain with Main.

**File question transfer (T9-F1 to F3, 2026-12-31).** Main found that server waits without a click could
survive a self-close, the receiving tab could run out of places, and a foreground close could show a neighbour.
The window now ends those waits first, counts the opener's own waits and returns to the receiving tab.
Self-review checked the count before and after transfer and the fallback when the opener is full.

**File completion (T11, 2026-12-31).** Review found unchecked short writes and late file errors in downloads
and copies. Self-review also found a discarded close result on Blob downloads. Patch 0015 checks each segment
and waits for the file server before completion. The window checks lengths, publishes copies after checked close
and removes incomplete output. Browser and device checks remain with Main.

**Files on a return to a form (T12, 2026-12-31).** Review found that a history number could stand in for
a browser request, a restored frame could lose its process, and a long list took quadratic work.
Patch 0015 bounds and checks the names, verifies the browser's entry and receiver, and ignores a saved
child submission missing permission. Chosen copies use 128 random bits per directory. Self-review covered
the new tab, same-process and deferred swap paths. Browser and device checks remain with Main.

**Pasted and dropped HTML (T13, 2026-12-31).** Review found that the editor inserted HTML without
the origin check used by the script reader. Patch 0015 shares the markup and subresource URL filter.
Self-review covered same-origin input and the empty result after cleaning. Main has the browser and device runs.

**Questions, editing and process changes (T14, 2026-12-31).** Review found clipped controls, repeated
layout work, a click before a moved box was painted, missing question and edit counts, an unchecked
drag hotspot, a lost destination during a leave question, and crashes attributed to an ambiguous memory
counter. The window wraps and caches question text, checks the painted position and accounts for more
edits and questions. Patch 0015 constrains the hotspot, repeats process selection if necessary and checks
for critical pressure at exit. Self-review included the chooser follow-up for growing and size-zero files.
An earlier shortage can go unreported. Other memory class limits need device measurements.
Main has the browser and device runs.

**Earlier downloads (T15, 2027-01-01).** Review found that using a click to retain a server wait
lost genuine exports and let earlier pages occupy every place. The tab now keeps four earlier waits and
four for the current page. A late question counts toward silence. Server waits prevent sleep. Each
download cross waits for its own painted place. A locked temporary file is tracked through shutdown
and the next run checks for abandoned copies. Self-review covered transfer, the oldest eligible wait,
event timestamps, file identity and shutdown during a copy. Main has the browser and device tests.

**File completion and save questions (T16, 2027-01-01).** A broken chunked transfer could look
complete, the converting page supplied the save question, two writers missed write or close errors
and network sync could block other loads. Patch 0015 uses the network loader's facts, restricts the
connection-close rule to unframed HTTP/1.x, suppresses unreliable lengths and checks all four writers.
Self-review covered redirected worker requests, queue ownership, first-error retention and completion
after close. Full series replay, focused host checks and build inputs here. Main owns browser and device
runs. The process boundary on conversion has source review only.

**Restored forms and redirects (T17, 2027-01-01).** A change in the order of frames could
end a page on reload. Saved files could follow an entry to a different address and a bodyless redirect
could repeat "Send again". Check one matching frame anywhere in the entry known to the process for
a refusal only. Limit saved paths to the entry address and report lost file permission in the current tab.
Self-review covered sender and destination checks, deferred swaps and callback teardown. Series replay,
focused host checks and build inputs here. Main owns browser and device runs.

**Pasted and dropped markup (T18, 2027-01-01).** Cleaning left embedded pages, forms and
positioned boxes in HTML from another site. Patch 0015 removes embedding elements and form wrappers
before layout and restricts inline style after WebKit has merged the document rules. Both readers keep
the origin check. Self-review covered traversal during mutation, nested forms, responsive picture URLs,
mail and phone links and the last serialization step. Host checks and patch replay here. Main owns
the runs with the real DOM, layout and clipboard.

**Keys, boxes, files and memory (T19, 2027-01-01).** A small pointer movement could choose
a menu item. A returning or resized box could accept a press before paint. Empty or oversized paste
could erase a selection and queued input could see stale menus. Fix those cases and broaden the key
check for sleep. Ordinary left clicks lack an editable hit result. A background download notice could
disturb the foreground tab. Scope the notice, follow a linked downloads directory, bound shutdown cleanup
and retry a name lost to concurrent cleaning. Restart stored downloads at the last cache lookup address
even after validation. Observe memory pressure on the control descriptor while the process lives.
Self-review covered event time, partial files, cleanup lifetimes, cache handoff and monitor lifetime.
Host checks and series replay here. Main owns browser and device tests. An unobserved pressure change
can still be missed.

**Connections across tabs (T20, 2027-01-01).** Seventeen long-lived transfers could fill
the shared curl pool and block loads from unrelated sites. Patch 0015 raises the Thylacine default
to 128, keeping six per host and the launcher's existing overrides. Self-review traced the scheduler
through `curl_multi_poll` and the growing poll array. A native process has 4096 handles and the Pouch
and kernel poll limit is 1024 entries. More than 64 entries can require allocation. Linux inherits
its descriptor limit from the runner. Series replay, host checks and build inputs here. Main owns
the concurrent browser runs and device verification.

**Allowed HTML on paste and drop (T21, 2027-01-01).** Removing known unwanted elements still
left dialogs, labels and other controls. Patch 0015 now allows only specified HTML elements and attributes
in both passes. Discard whole embedded or active subtrees, unwrap other unknown elements and keep
their text. Limit markers to CSS keywords and exclude decoration thickness. Self-review covered foreign
namespaces, tag-specific attributes, nested wrappers and the visual serializer. Host checks and series
replay here. Main owns real DOM, layout and browser runs.

**Exit pressure and copy setup (T19 follow-up, 2027-01-01).** A memory recovery notification
could arrive before the process close. Remember the transition out of critical pressure for one second
without a timer. This is a heuristic. A failure to inspect or lock an exclusively created copy could also
leave an empty file that later cleanup could never lock. Try to unlink it immediately and preserve the
first error. Self-review covered notification order, repeated samples and the bounded lock retry.
Host checks and series replay here. Main owns browser and device runs.

**Line breaks in pasted blocks (T21 follow-up, 2027-01-01).** Removing every wrapper could
join a summary to the next sentence or a legend to a field label. In both passes a listed HTML block
wrapper becomes a fresh div containing its children in order, without attributes. Other wrappers
still unwrap in place. Self-review covered nested wrappers, discarded subtrees and failed insertion.
Host checks and series replay here. Main owns the real DOM and browser runs.

**Process monitors, downloads, keys and paste (T23 and T22, 2027-01-01).** A monitor held by
a page after process exit could exhaust the loop. Monitors now stop on shutdown and yield scarce
slots. A final account query and the page's own usage qualify the memory diagnosis. A lost worker
could leave a download open or a preload could supply the wrong file. Worker loss now reports one
failure and the response selects the body. Curl distinguishes resets from TLS close and pauses
after a failed poll. Pasted paragraphs retain the editor's two marks and font scaling is bounded.

A held key could write after Control went up without protecting the tab from sleep. Each press and
repeat now counts by its own modifiers. A paste that will not fit alongside unselected text gives
a notice. Lockless servers and remapped owners no longer prevent a copy. Earlier file questions
share neither silence nor capacity with ordinary page questions. Server waits are bounded by page,
with a 30-second sleep exemption. The last background file notice survives, data URLs have no site
and a covered download cross must be shown anew. Self-review covered wait transfers, reentrant answers,
cancellation, visibility and copy identity. Local checks use the patch series, focused C++ stand-ins
and build inputs. Main owns integration, browser and device tests.

**File notices on page close (T22 follow-up, 2027-01-01).** A page could close itself before
the user had time to read a download failure. Only a file notice still showing for the closing
tab now travels like one kept in the background. A newer refusal at page end replaces it.
Self-review covered user closes, replacement in place, changes of foreground and repeated
closes. Local checks use a focused C++ stand-in and build inputs. Main owns the browser runs.

**Downloads and pasted paragraphs (T24, 2027-01-01).** A last worker message after cancellation
could end the page process. Late messages are discarded and a failed writer stops the worker.
A file could start after the deciding page left. The engine now keeps that page's visit and
address and bounds unstarted approvals to eight per process. The browser receives a worker flag.
Curl's diagnostic replaces the socket number for missing TLS shutdown. A paragraph mark no longer
participates in visual serialization, which could double it. Horizontal overflow remains up to the
editor. Self-review covered cancellation, callbacks and weak ownership. Local checks cover patch
replay, focused stand-ins and build inputs. Main owns integrated browser runs.

**Downloads crossing process shutdown (T24 follow-up, 2027-01-01).** Review found a race in the
first approval cleanup. The browser could cancel a cross-site file already started by the network
when the provisional page process ended. The network now retires only unused permissions and
reports starts that cannot proceed. The browser counts commits from its own frame tree. Self-review
covered the order of the two channels, absent loaders, sessions and handlers, and late grants.
Local checks use replay, focused stand-ins and build inputs. Main owns cross-site browser runs.

**Approval before first connection (T24.9, 2027-01-01).** An absent page connection at approval
could mean the page had yet to connect. The UI now reports process exit behind its pending grants.
The network retires them then only if no connection remains. Self-review and local checks cover
first connection, late grants, exit before disconnect and a conversion in flight. Main owns browser
verification.

**Earlier files, sleep and notices (T25, 2027-01-01).** A late start could count against the
wrong page. A site could split its waits across visits and a silence could affect unrelated files.
The engine visit follows each record. Earlier waits group by site or site-less visit. Only the
chosen waiting records carry a refusal across a tab change. Sleep and crashes no longer evict waits.
Background server requests cannot renew protection forever. A saved worker transfer protects its
tab. A short visit restores the file notice and a closing tab without an opener can report to the
front. Cleanup leaves recently written copies alone even if a lock becomes available. Self-review
covered answer reentry, tab transfer, admission, notice ownership and lock timing. Local checks use
focused stand-ins, the manual and build inputs. Main owns integrated browser runs.

**Pasting bare elements (T26.1, 2027-01-01).** In Linux round 213, `clip-clean` lost the page
process on cross-site paste. A bare element such as `<b>` can have no attribute storage.
Both cleaning passes now check for attributes before reading them. Self-review and local
stand-ins cover bare parents and leaves, filtering on their children and siblings, and the
second pass after stripping the last attribute. Main owns the Linux rerun and is investigating
the separate loss of list content in `clip-lists`.

**Copying across controls (T26.2, 2027-01-01).** Only the last two words of `clip-lists`
arrived in Linux round 213. The copy walk could leave a control through internal slots it
had skipped on entry, wrapping earlier text in an extra `select`. Patch 0015 shares the text
iterator's parent rule with markup, selection filtering and the walk to the end of the range.
Self-review and local traversal checks cover ordinary content, lists, disclosures, an end
inside a disclosure and page-defined slots. Main owns the browser runs.

**Helper shutdown (after the tabs, 2027-01-01).** Linux rounds 213 and 217 recorded three
crashes in lock operations near libcrypto. Those cores lack process roles and other threads.
Source review found that a helper could return to libc cleanup with curl workers still running.
Patch 0017 ends helpers directly after explicit finalization and avoids a second storage close
after UI disconnect. Self-review covered the storage queue, cookie database, curl caches,
diagnostic output, startup failure and the page's network connection failure. The Linux
`helperexit` test distinguishes startup rejection from successful finalization. The original
three traces alone cannot establish their cause; the 24 of the next paragraph can. With this
patch alone none of 400 ends on Linux fell (run 53090515692).

**Retiring Alt-Svc (patch 0018, 2027-01-01).** Main reproduced 24 network process crashes
with the round 220 engine in Linux run 53084933511. Complete traces show curl closing a handle
on its worker during process cleanup. Saving Alt-Svc on handle close also costs a file rewrite
and can leave temporary files. Patch 0017 addresses helper lifetime independently. Patch 0018
disables Alt-Svc, suppresses the directory and removes old list and temporary files. Self-review
covered the store lock, links, bounded batches and the shared startup deadline. Linux checks
cover a fresh HTTP visit, private and second launches, old files and directory links. With both
patches none of 400 ends fell, and no home held a list or a temporary file of one (run 53092548698).
Round 224 had every run right and saw planted faults 407 to 411.

**Connections for navigation (patch 0019, 2027-01-01).** A page could occupy curl's
whole pool across many hosts. WebSockets ran outside that pool. Both now ask the same
queue, with per-process and per-page limits and a reserve for a browser-confirmed load.
Self-review covered page grants surviving teardown, process swaps, redirects, cancellation,
worker removal and the window callback. The patch series replayed, the pinned IPC generator
accepted both messages and focused queue checks passed with stand-ins. On Linux one
page gets at most 32 lines and one server 5, and with four tabs that ask for more than
there is a typed address still loads (`loads-one-*`, `loads-all`, round 235).

**Connection accounting follow-up (0019, 2027-01-01).** Main found that preflights
shared one anonymous allowance across tabs. Carry the peer into those checks and the other
loads they accompany. Count remote workers across sites as a single page, with a separate
sender for background work inside it. Delay the notice by half a second. Self-review covered
a peer hosting both a tab and a worker, cache attribution, redirects and timer lifetime.
The series replayed, the IPC generator accepted the worker grant and focused queue checks
with stand-ins passed. In round 235 the workers of three websites have between 40 and 48 lines
together (`loads-one-workers`), and `loads-one-asks` is right.

**Connection queue build correction (0019, 2027-01-01).** Round 225 stopped at
`CurlConnectionQueue::finished()`. The test double accepted `remove(i)`, which WebKit's
`Vector` lacks. Use `removeAt(i)` before invoking the callback. Clang reproduced the
error on the full scheduler source with the pinned WebKit headers and accepted the fix.
All six scheduling checks with the corrected double passed. The 23 patches replayed.
Rounds 225, 227 and 228 give no runtime evidence for the affected series. Round 229
was the first that compiled it.

**Service worker download decision (0020, 2027-01-01).** Main measured 682 MB in
the worker while a 600 MB save awaited an answer. Defer the reader's first pull and
send data in pieces of at most one MiB. Keep an existing buffer segmented. Self-review
covered a fast answer, cancellation, destruction on the worker and stale client identity.
The patch series replayed. Focused checks with stand-ins covered a single resume, message
boundaries, 150 and 600 million bytes and a refused send. `saves-worker-piles` and
`saves-worker-large` are right on Linux. On Thylacine a
worker's file of 150 MB comes whole into ~/downloads (`ls-halcyon-session-boosty`).

**Opening WebSockets (0021, 2027-01-01).** Main's `sockets-stuck` waited over
five seconds for another page's socket on round 220. The stream thread was blocked in
`curl_easy_perform`. Use one multi handle for opens and poll established sockets with them.
Self-review covered cancellation during setup, failed adds, completion identity, EOF on a
writable socket and the lifetime required by curl 8.24.0 for `CONNECT_ONLY`. All 21 patches
replayed. Focused checks with stand-ins and the pinned curl headers passed.
`sockets-stuck` is right on Linux. On Thylacine four
WebSockets over TLS are answered while a fifth server stays silent, and the line of
that one ends with its page.
The inherited branch checker still looks for `chrootCall`, absent since 2a45a3cd45.
The same failure reproduced on f2620b4ca. Main's 892b650c4e already checks the replacement
mount flag. Its checker and self-test passed all 27 comparisons over this series.

**Resuming a worker byte stream (0020, 2027-01-01).** Self-review found that
`ReadableByteStreamController::fillReadRequestFromQueue` can enter JavaScript on the
first read. The posted worker task now takes the VM's lock around that read. The worker
alone takes the continuation, after the IPC queue has released its connection lock.
The focused checks and 21-patch replay passed, and so did the browser's runs with byte
streams (`saves-worker-bytes`, `saves-worker-rests`, round 235).

**Buffered WebSocket input (0021, 2027-01-01).** Main identified a pause when
TLS reads ahead and the server then stays silent. The pinned curl requires another read
after a successful one. With a simulated single readiness event the original loop delivered
16,384 of 60,000 bytes. Retrying once per turn delivered all 60,000, including when reads
were capped at 4,000. Self-review and focused checks with stand-ins covered a second active
stream, a return to waiting on `CURLE_AGAIN`, cancellation, EOF and receive failure. All
21 patches replayed. `sockets-secure` is right in round 235.

**WebSocket close deadline (0022, 2027-01-01).** Main reproduced a connection
surviving the departure of its page on round 224. A silent server could hold the tab's
connection place indefinitely. Give a live page five seconds without write progress
and five seconds for a reply. On departure, bound the whole wait and shorten it after
the last write. A peer's close could also lose its reply to immediate teardown. Let
the echo drain. Self-review covered blocked writes, departure during a script close,
late callbacks and release of the connection place. All 22 patches replayed. Focused
C++ checks with stand-ins covered both close orders, partial writes, cancellation,
failure, timeout and channel removal. The browser's runs `sockets-leaves` and
`loads-one-left` came after the next paragraph's repair.

Main's review found two regressions in the first draft. EOF, failure or a timeout
during the echo could replace a valid server close. A page kept for Back could let
slow writes renew a script close indefinitely. Keep the peer's code and reason and
notify the network of departure on caching, with the client still attached. Five
focused C++ checks with stand-ins failed on the draft and passed after the repair.
Self-review covered late callbacks, repeat suspension and the pending close event.
All 22 patches replayed. All `sockets-*` runs are right in round 235, with
`sockets-leaves` and `loads-one-left`.

**Service worker download lifetime (0023, 2027-01-01).** Main reproduced a failed
17,000-byte save after 15 seconds at the question with no page of the site open.
Even a whole response could lose its worker to the last-client timer. Keep the
producing worker while its question or transfer is live. Leave replacement and
unregistration free to interrupt it. Self-review traced the file queue, failure
notice and cleanup, including another origin using the same host. Focused C++
checks with stand-ins covered overlapping files, the last close, idle checks, stale
connections and a worker restart. All 23 patches replayed. The browser's runs for
waiting, cancellation, release and interruption (`saves-worker-typed`, `-asked-whole`,
`-kept`, `-freed`, `-freed-asked`, `-freed-beside`, `-left`) are right in round 235.

**Open P3 from review of 0023.** A waiting update can replace the worker when
the last client leaves, even without `skipWaiting`. An unfinished download can then
break off. The download keeps the worker from idle retirement but does not count
as a pending event for activation. Whether to delay automatic activation for a
download remains open. The idle sweep and `terminateWhenPossible` with a live file
have only been checked with stand-ins.

**Worker byte stream during collection (0020, 2027-01-01).** Main's Linux round 229
exposed a missing reference while the save question waits. With garbage collection,
`saves-worker-bytes` failed eight times out of eight. Without the garbage it passed eight
times. An ordinary stream passed six times with garbage. The response now marks the stream's
children before the first read. Self-review covered the cloned branches, collection during
replacement, cancellation and worker shutdown. All 23 patches replayed. The pinned bindings
generator emits the visitor for marking and output constraints. The visitor passed a host
syntax check with real WTF locks and references and stand-ins for the JS and DOM types.
With it `saves-worker-bytes` is right in round 235.

**Slow consumers (0024, 2027-01-01).** Main measured Linux round 229's browser
with 600 MB responses. The server finished sending both. With a busy page, the network
process peaked at 1,114 MB. During a worker save question the network process peaked at
884 MB and the worker's process at 960 MB. The network cache stops collecting a response
above one eighth of its capacity (at most 128 MiB at the normal settings). The samples
cannot separate memory retained by the allocator from outstanding copies.

Curl queued buffers before the network main loop could hand them to IPC. The receiving
process could read them faster than its page dispatched them. A passed-through fetch
could also append them to the worker's pending response without a JavaScript stream.
Pause at eight unacknowledged batches. The page dispatch and any worker data task share
the acknowledgement. The worker holds its share through the save decision.

Self-review covered synchronous loads, timer flushing, cancellation and receiver loss,
duplicate replies, reentrant unpause and connection retirement. All 24 patches replayed.
The IPC generator accepted both messages. Host Clang checked the full curl request and
scheduler, plus delivery fragments with real WTF types. Focused logic checks included
tiny writes, replay, withdrawal and failed resume. A separate receipt simulation handled
500 and 600 million bytes. In round 235 no process of the browser passes 168 MB in
`loads-piles` and 89 MB in `saves-worker-passes`, and `saves-worker-counts`,
`loads-drains`, `loads-withdrawn` and `saves-worker-refused` are right.
Forage A10 caught a missing directory for the IPC generator's tracking file. The sparse
manifest now includes `Source/WebKit/Scripts/webkit`.
The limit on memory is measured on Linux alone. On Thylacine the whole device set is
right with 0024, and no process was measured there for it.

**Synchronous loads behind paused transfers (0024, 2027-01-01).** Main's review
of b2d29bf9f found a deadlock. Five paused responses can fill one server's ordinary
places. A page waiting in synchronous IPC cannot dispatch their receipts. A worker
running a private loop for synchronous XHR or `importScripts` has the same problem.
Workers can themselves depend on the page's main loop, so the two kinds of caller
have separate reserves after normal admission. Both can wait for either applicable
place within the existing queue limits. The worker hint leaves delivery bounded.

Self-review traced preflight, redirect, retry, withdrawal, same-resource reuse and
the low-priority scheduler. Cancelling a paused handle also needed to wake curl's
poll. The old redirect handle now retires independently of the next hop's checks.
The 24 patches replayed. The message and parameter generators and host syntax checks
for the curl request and scheduler passed. Eleven compile-time queue checks with
stand-ins passed. They rejected five variants that removed the reserve, pooled the
classes, lost a release, omitted curl host headroom or skipped an eligible waiter.
`loads-sync`, `loads-sync-worker`, `loads-sync-imports`, `loads-sync-asks`,
`loads-sync-both` and the longer `saves-worker-thinks` are right in round 235.
Main is tracking receipt integrity separately (P3).
The memory bound assumes that the recipient acknowledges batches after delivery.

**Ordinary redirects and preflights (0024, 2027-01-01).** Main reproduced a
deadlock with six cross-origin requests. All three
runs of `loads-led-asks` stalled with nine-byte redirect bodies. All three passed
with empty bodies. The old transfers paused at their headers and held every
ordinary place needed for the next preflight. Extend the early cancellation from
62dfaa340 to all callers. Keep the task alive through the redirect decision.

Self-review covered refusal, manual redirects, HSTS upgrades, pending downloads and
handle removal. All 24 patches replayed. Host Clang checked the changed fragment
with WebKit's curl request and WTF references. Ten compile-time queue cases with
stand-ins reproduced the old stall at five and six, passed the four-request and
empty-body controls, and drained the revised cases. `loads-led-asks` and its control
`loads-led-few` are right in round 235.

**Service workers answering waiting workers (0024, 2027-01-01).** Main's Linux
round 233 passed `loads-sync`, `loads-sync-worker`, `loads-sync-imports`,
`loads-sync-asks`, `loads-sync-led`, `loads-sync-same`, `loads-sync-both`,
`loads-led-asks`, `loads-led-few`, `loads-withdrawn` and `loads-drains` three
times each. This covers the previous two fixes. The new `loads-sync-served`
stalled three times and passed three times without 0024. The dedicated worker
held five paused responses and waited for the service worker. That worker needed
one of those places to fetch its answer.

Use the existing worker reserve while the same service worker has a matching
open fetch. Check at admission, including preflight and later hops. When an
event joins an earlier request, reconsider the sender's queue after publishing
the event. Self-review covered cancellation, replacement of the context, fixed
charges through removal and the scope of the check. It applies to all requests
of that service worker while it answers, since the network process cannot
identify the JavaScript promise supplying the answer.

All 24 patches replayed. Host Clang checked the curl request and scheduler, and
the context fragments with WebKit's WTF types. Fifteen compile-time queue cases
and a separate event matching check passed with stand-ins. They caught eight
variants across admission, rechecking, sender, context, page, worker and event
lifetime. `loads-sync-served`, `loads-sync-served-late` and `loads-sync-served-asks`,
where the service worker's own request needs a preflight, are right in round 235.

**Service worker output (0025, 2027-01-01).** Main measured round 233
on Linux before this fix. After approval, `saves-worker-slow` held the writer
alone for eight seconds. Only 107 MB of a 1 GB file reached disk and the network
process held 879 MB. With the whole network process stopped, `saves-worker-stops`
left 698 MB with the worker and about 280 MB in shared buffers in transit.
`loads-served-piles` held the receiving page busy and measured 1,211 MB in the
process shared by the page and its worker. Each case failed three times.

Limit each fetch to eight outstanding pieces of at most 1 MiB. Confirm writes
after `writeAll` and page consumption through the existing loader receipts.
Delay the next stream read, upstream receipt release and EOF as appropriate.
Already built bodies, blob input and a script's own queues can still occupy
producer memory. Self-review covered the decision racing pushed data, worker
teardown, cancellation, local response rejection and the final partial piece.

Replayed 25 patches and generated the three changed IPC receivers. Host Clang
checked delivery and continuation fragments with WebKit types and stand-ins.
Seven compile-time cases covered both destinations, a 100 MiB plus 17 byte
chunk, empty input, out-of-order replies, cancellation, a failed send and
forwarded data. Seven deliberately broken variants failed. All 449 existing
test faults applied to scratch sources. On Linux with the fix the process of a
busy page holds 121 MB. With the disk held, the network process has 12 MB of its
own. With that process stopped, 21 MB stay with the worker and 47 MB in transit.

**Worker shutdown after EOF (0025, 2027-01-01).** Main found in review
that 5a29e8627 could fail a complete answer on a worker update while the page
or writer still owed a receipt. It could also discard a completed navigation
awaiting a decision. Keep the decision with the navigation client. After
shutdown it can send a completed body of up to 8 MiB in one window. For data
already submitted, queue EOF after the last piece on the same connection.
A live worker still waits for receipts. An unsent tail at shutdown fails.

Self-review covered decision ordering under the connection lock, late replies,
cancellation and file queue ordering. All 25 patches replayed. Host Clang
checked the sender and shutdown paths with WebKit buffers and stand-ins.
The earlier shutdown path failed the new checks. All 23 compile-time cases
passed on the revision, including both destinations, the exact limit, one
byte over, a failed send and retirement after the last refill. All 453 test
faults applied to scratch sources. On Linux `loads-served-over` failed with the
first version and passes with this one. Fault 460 takes the change back.

**Small chunks in worker responses (0025, 2027-01-01).** Main timed a
20 MB response from a page's own worker on Linux. With a receipt per chunk,
chunks of 1,000, 4,096 and 16,384 bytes took 4,038, 625 and 183 ms. The same
browser without 0025 took 2,533, 285 and 103 ms. Send the first chunk at
once and combine small ones while a receipt is due. Keep both limits of
eight unconfirmed messages and 1 MiB per message.

Self-review covered ordering across mixed sizes, cancellation, a refused
final send and worker shutdown before the first receipt. A short group goes
out at EOF or on the last receipt even if the stream stays open. All 25
patches replayed and the three IPC receivers regenerated. All 453 test faults
applied to scratch sources. Host Clang checked sender fragments with WebKit
types. With stand-ins, 39 compile-time cases passed and 20 broken variants
failed. The same sender passed 60 size boundaries and a 300,000-byte worker
shutdown case. For the three 20 MB inputs, draining receipts at a full
window took 357, 88 and 87 data messages respectively in this simulation.
Main timed both browsers in turn on one Linux machine, five times each. The
medians for 20 MB in chunks of 1,000, 4,096 and 16,384 bytes are 167, 83 and
82 ms, against 2,516, 267 and 104 ms without 0025. `loads-served-edges`, `-mixed`,
`-short` and `-over-fine` cover the order and the ends of the groups.

**Reading an open response (0026, 2027-01-01).** Main reproduced a
stall on Linux without 0025. The page paused for 500 ms after the first
read. In three runs each, both `loads-open` and `loads-served-short` stopped
after 2,000 or 3,000 of 4,000 bytes. All three `loads-open-ends` controls
passed. The loader buffered bytes while the reader was busy. The next pull
recorded demand but left those bytes waiting for more data or EOF.

Feed the buffered bytes on that pull. Self-review covered the first pull
before source publication, a second read during enqueue, cancellation and
the last bytes before close. All 26 patches replayed. Host Clang checked
the changed paths with WebKit types and stand-ins. The old code failed the
open response case. The revision passed 17 compile-time cases, including
partial reads, repeated pauses and cancellation during delivery. Eleven
deliberately broken variants failed. All 457 test faults applied to scratch
sources. On Linux `loads-open`, `loads-open-into-300` and `loads-open-into-9000`
fail without 0026 and pass with it, and `loads-open-cancels` passes with both.
On Thylacine a page reads an open answer over TLS to its last byte
(`ls-halcyon-session-boosty`, leg `news`).

## Remaining work (in order; BROWSER-DESIGN section 9)

| Phase | What | Exit |
|---|---|---|
| **B-0** | `JSCOnly` cross-build, JIT off (asm LLInt + IPInt). Source lives OUTSIDE this repo (a `webkit-thylacine` fork beside `llvm-thylacine`); the repo carries the build wiring and patches. | `jsc` runs on the device; the measured list of P1 gaps |
| **B-1** | P1, the anonymous-memory surface. **Scripture LANDED 2026-09-23** (O-1 resolved; ARCH 6.5); five gated chunks, **all LANDED by 2026-09-25**: | |
| B-1a | **LANDED 2026-09-23 `839c1745`; holotype audit r1 (Fable 5.1) 0 P0 / 1 P1 / 1 P2 / 4 P3, closed at `3fc95125` (SMP gate 5 rows x 10/10 clean) -- F1 the FILE page-in's admission spanned an unlock (a protect to none mid-page-in yielded a readable PTE on a guard), F2 four quadratic list passes + the per-page uninstall under a non-preemptible lock; both fixed with regressions, F5 (an over-charge after a D-3b window inside a touched lazy mapping) OWNED by B-1a'. The pouch (musl) substrate's `mprotect` was still ENOSYS -- closed at B-1b.** permissions: `burrow_reserve` (124) + `burrow_protect` (125) + `PROTECT_SEAL`; the phenotype `mprotect` row + exact `PROT_NONE`/`PROT_READ` mints; `cow.tla` extended FIRST behind `ALLOW_PROTECT` (bugs 4-6; additive by measurement, `cow_protect` 10636 states). Built beyond the letter: multi-mapping ranges all-or-nothing + a merge pass (ARCH 6.5 amended as built); the fork's per-Burrow clone dedupe; the eager-ANON fork share keyed on the ceiling; the lazy-piece detach uncharge. 1632/1632 kernel tests; `/protect-probe` + `/protect-guard-child` at boot. Audit-bearing. | probes with REDs; the `burrow_protect(X)` deny path; SMP gate; audit closed |
| B-1a' | **LANDED 2026-09-23 `387ffcd8`** capacity: the range detach (`vma_detach_range_in`; native 38 and the phenotype `munmap` are both the range form; holes permitted, an empty range answers 0); the charged sparse pagemap (`kernel/pagemap.{c,h}`) replaces the flat `filepages` array and lifts `BURROW_RESERVE_MAX` to the window; the I-32 default = the user pool = RAM minus max(256 MiB, RAM/8); the >256 MiB detach refusal is gone; the pool is PHYSICAL (charged at allocation, returned at free -- page tables and pagemap nodes included; a fork costs the pool only its node mirror); hardware page tables are charged to the space and reclaimed as they empty (audit r1 F1); `/proc/<pid>/status` reports `tables:` and `file:`; the pool reclaims idle images' pages before it refuses and a mapped FILE page is charged to its holder per leaf (audit r2 F8); the COW break replaces its leaf in place and a fork keeps the parent's tables (r2 F9). `specs/capacity.tla` (ChargeConserved / NoOrphan; `check-capacity.sh`). Audit-bearing. | a 4 GiB reservation round-trips (`detach.four_gib_reservation_round_trips`; `/capacity-probe` sees the census rise and fall from EL0); the reserve holds under a memory bomb (`capacity.pool_refuses_users_keeps_tcb`; the round-1 attack -- one page per 2 MiB, decommitted -- refused within one touch of the room, tables counted, everything returned: `capacity.memory_bomb_leaves_the_reserve`); SMP gate; holotype r1 (Fable 5.1) 0 P0 / 2 P1 / 0 P2 / 5 P3, all fixed; r2 (Fable 5.1, on the close) 0 P0 / 0 P1 / 2 P2 / 2 P3, all fixed; r3 (Fable 5.1, on the round-2 fixes) 0 P0 / 2 P1 / 0 P2 / 3 P3, all fixed; r4 (Fable 5.1, on the round-3 fixes) 0 P0 / 1 P1 / 0 P2 / 4 P3, all fixed -- F17: an EL0 alignment / external abort was answered as handled and re-faulted forever, a `snare:bus` death now (`/bus-probe-child`) |
| B-1b | **LANDED 2026-09-24 `037f511d`** Pouch: `mmap` mints at the prot asked for over `SYS_BURROW_RESERVE` (PROT_NONE reserves; X EACCES); `mprotect` -> `SYS_BURROW_PROTECT` (four arguments; Linux's normalisation); `madvise` DONTNEED / FREE -> `SYS_BURROW_DECOMMIT`; `MAP_FIXED` over one's own anonymous mapping = discard + reprotect (never a creation); partial `munmap` = the range detach; mallocng's `USE_MADV_FREE` on; the pthread guard real; the main stack 8 MiB with `AT_STACK_BASE` / `AT_STACK_SIZE` in the auxv (libc derives, never mirrors); the phenotype `madvise` row (233) pulled forward (VIVARIUM 6.28). `__NR_mmap` is back at the sentinel, so musl's one raw caller, `__init_tls`, maps through `__mmap` (0046, required by the parking; the kernel's Clade CL-4 arm had served its six-argument call). Patches 0044 / 0045 / 0046. Audit-bearing. | `/pouch-hello-mem` (twelve legs; the mallocng witness measured 4263 -> 2339 -> 11 pages full / half-freed / all-freed, identical at both smp counts), `/pouch-hello-guard` (a write into a worker's guard dies of `snare:segv`), three legs on `/pouch-hello-threads` (8 MiB, a 4 MiB frame, every worker's `---p` guard row), pheno-probe L23j-L23t; six sabotages red by name (the AT row); 1667/1667 both smp |
| B-1c | **LANDED 2026-09-24 `96b51346`** native: libthyla-rs's `ThylaAlloc` is thyla-heap (`usr/lib/thyla-heap`) -- dlmalloc 0.2.14 (vendored from rust-src) over lazy reservations the platform owns: segments carved at a bump pointer in the latest reservation (256 MiB, doubled per live reservation to 32 TiB, asked again at half when refused), `free_part` = decommit + bump rollback, `free` = detach of a whole reservation, a carve never filling its reservation so none can merge; a block of 256 KiB or more, or aligned to 256 KiB or more, is a reservation of its own, detached on free (the operator's vote). The fixed heaps, `ThylaAllocN` and `slurp`'s 2 MiB cap are gone; the six filters that do not need their whole input (cmp, grep, cut, uniq, wc, tail) stream it (`coreutils::stream`), because a lazy heap's exhaustion is a fault kill = exit 1 = cmp's "differ" (HT09.R4-F2); a line is bounded at `LINE_MAX` (64 MiB), nothing is collected from one (grep's matches and cut's fields go out as found; cat's transforms stream with no line held), and a filter whose reader leaves stops, silent, with its status (#54). The manual's bound is the reader's peak on this heap (worst 5504 KiB of 8192; MANUAL-DESIGN 8.1). `/heap-probe` (joey, every boot): 64 MiB of small blocks +16432 pages, 13 left after free with no trim asked; a trim returns the 243 pages the frees kept; a 32 MiB block returns every page under a live small one; a reservation switch releases the emptied first; churn 1070 vs 48 ns/page/cycle either side of the 2 MiB trim threshold (B-1b's F4). Device sabotages RED by name: decommit + detach answering without the syscall; the trim a no-op (211 pages against <= 32); each half of the gone-reader policy (five checks); round 2's fixes reverted (the banners and `-` of head and tail, `tail -n 0`, grep -c's verdict with no reader, ns's raw write): exactly those eight of 93 checks; round 3's reap-first capture restored (the boot hangs at the first capture check) and its other fixes reverted (six of 101); round 4's `tail -n -N`, `--` and head's overflowing count reverted (four of 105). Holotype r1 0 P0 / 1 P1 / 1 P2 / 10 P3, r2 0 / 0 / 1 / 8, r3 0 / 0 / 1 / 9 and r4 0 / 0 / 0 / 9, clean (Opus 5.5 fallback, all four, merged with the parallel self-audits), every P0-P2 fixed. | the page count rises past 4 MiB and FALLS after free, sabotaged once |
| B-1d | **LANDED 2026-09-25: B-1d-u `3b52d769`, B-1d `dfdd6344`** dlopen: `SYS_BURROW_MAP_FILE` (126) over D-3's arms, `addr` read under `BURROW_MAP_FIXED`, every executable window vouched (EACCES); PT_INTERP for every phenotype, one level, resolved in the Proc's namespace; `libc.so` is musl's loader (a second configure through the fork clang; 0047 file maps, 0048 RELRO as a protect reduction); the fork driver's `-shared` / `-pie`, `-static-pie` refused; the initrd serves directories (row 16), keeps its programs in `bin/` and the loader in `lib/` (row 17), and joey mounts `lib/` MBEFORE the disk's `/lib` (B-1d-u's covered member, row 15). Holotype r1 clean, r2 dirty (4 P0-class breakers of the `bin/` move, then 0/0/1/5), r3 clean (0/0/1/6 with the self-audit; five EXTINCTION rewordings reverted, the operator's call; `CoveredIsItsPoint` given its buggy cfg), all Opus-on-Opus (Fable 429); 18 sabotage legs; test-fault 8/8; full smp matrix 50/50; TLC 27 cfgs (`specs/check-territory.sh`). | a Pouch `.so` loaded on the device; the two deny paths -- **MET**: `/pouch-hello-dlopen` on every boot (loader, MNOEXEC EACCES, confined ENOENT with a control each side of the pivot, load, segments, RELRO) |
| B-1d-v | **LANDED** 46d943c5 (three votes after B-1d's landing, a fourth after audit round 1): `SYS_MOUNT` refuses what Plan 9's `cmount` refuses, `ENOTDIR` for a source/point type mismatch under any flag and for any mount but `MREPL` at a point that is not a directory (`dec-2026-09-25-mrepl-only-at-a-file`, which replaced `dec-2026-09-25-sys-mount-emount`); joey's five extinction bodies name `bin/joey`, the prefix and the tool-matched bodies alone being ABI (`dec-2026-09-25-extinction-bodies`); the loader's refusal of `LD_*` made policy, static programs as found (`dec-2026-09-25-musl-secure-loader`, docs only). Audited Opus on Opus (Fable out of credits); round 2 found every `/srv/<name>` node keyed at the registry root, fixed with a `qid.path` per post. | both refusals in kernel tests and on the device; alloc-smoke's file-over-`/srv` leg a refusal check; `devsrv.service_keys_distinct`; `territory.tla` re-run |
| devno-u64 | **LANDED 2026-10-06 `4fddeef4`** (before B-2; the owned lead B-1d-v's round 2 surfaced): the kernel's device number is 64 bits and never reused, so the mount key, the cycle check's key, `MNOEXEC` coverage and the Image cache key stay identities past 2^32 mints, which an unprivileged fork loop reaches; `t_stat.devno` widened in place over `_pad_dev` by operator vote (`dec-2026-09-28-t-stat-devno-u64`), its six naming mirrors in lockstep; diorama's maps device column is the glibc/musl split of the devno. Audit Fable r1 0/0/1/5, closed. | `territory_mount.devno_full_width` (stored key + cycle-check key legs), `territory_mount.devno_minter_crosses_2_32` (every later mint on a test boot lands above 2^32), `image.devno_full_width_distinct_entry`, `cons.stat_devno_full_width`, the devramfs and vivarium wide legs, the diorama selftest; each RED under a 32-bit sabotage of its copy (five groups). ci-smp-gate N=10 over default-smp1/4/8 and ubsan-smp4/8: 50/50, 0 corruption (22:01Z); ls-ci PASS on a --config ci bake of 0abf1af67 (the tip but for one test-only commit), first attempt. |
| seam-90 | **LANDED 2026-10-07 `ea18b94c`** (before B-2; the operator voted to close it): a death, a stop or a caught note unwinds the elected 9P reader at any byte; the partial frame stays with the client, so the next reader resumes it. Audit Fable r1 0/0/0/4, r2 0/0/0/3, closed. | `rendez.reader_recv_unwinds_{death,death_sleep,caught_note}`, `9p_srvconn_transport.reader_unwinds_mid_frame_{death,stop}` (a real SrvConn, the server stops 20 bytes into a 160-byte Rgetattr); RED on a discard sabotage (the two transport tests) and on main's kernel (all five). ci-smp-gate N=10 50/50 PASS, ls-ci PASS. |
| tag pool | **LANDED 2026-10-07 `d5326904`** (after seam-90, before the exit-close seam and B-2; the operator voted all four parts as one, and close EIO): the 9P tag table grows to the 16-bit tag space with an op share and an async share, a sync op waits for a tag, the reader applies every sync reply; `close(2)` returns EIO when the last close's write-behind flush failed. Audit Fable r1 0/0/0/8, closed. | `9p_client.full_pool_sync_op_gets_a_tag` (written first, RED on the seam90 tree), `.tag_table_grows`, `.async_share_leaves_sync_tags`, `.abandon_flush_fits_full_share`, `9p_session.flush_headroom_grows_table`, `.sync_owner_index`, `dev9p.wb_close_returns_flush_error`, `spoor.close_error_is_eio`; four RED runs, each sabotage red at exactly its predicted assertions. ci-smp-gate N=10 50/50 PASS (5 rows, no corruption); ls-ci PASS (55 s) |
| exit-close | **LANDED 2026-10-07 `ef64e4b3`** (after the tag pool, before B-2; the operator voted A, then B with C): the final close no longer waits on a server forever. A: a clunk on a thread no death reaches never waits, and the fid goes to the closer. A2: a flush a death ends keeps its run. B: an explicit kill forces the final close. C: a close that may not wait hands its staged run and fid to the closer, which writes the run, then clunks. With it, the Loom write-behind bypass (OPEN-BUGS 09:12Z): a Loom registration flushes the staged run, fails on a latched error, and stops staging. Audits: exit-close Fable r1 0/0/1/6, Loom r1 0/0/1/4 and r2 0/0/0/6, closed. | `9p_client.nowait_clunk_full_{share_defers,ring_takes_back}`, `notes.{death_reaches_predicate,forced_close_lifts_the_hold}`, `proc.kill_forces_final_close`, `loom.sqpoll_join_held_through_forced_close`, `p9_closer.{exit_close_hands_off_tclunk,dying_close_hands_off_staged_run,forced_exit_close_hands_off_flush,kthread_close_hands_off_staged_run,close_job_retries_a_refused_write,first_kill_forces_exits_close,loom_register_flushes_staged_run}`, `dev9p.{wb_dying_flush_keeps_run,wb_dying_wstat_keeps_staging,wb_wstat_keeps_the_latch,wb_dying_loom_register_keeps_staging,wb_loom_register_keeps_the_latch}`; ten RED runs on the final tip, each red at exactly its predicted tests. ci-smp-gate N=10 50/50 PASS (5 rows, no corruption); `check-net-poll.sh` clean; ls-ci NOT RUN (7.7 GiB free disk, a CI bake would not fit; owed) |
| **B-2** | **LANDED 2026-10-13** (B-2a through B-2e3) The JIT: JSC's separated WX heap on `SYS_JIT_CREATE` + `SYS_ICACHE_SYNC`; `CAP_JIT` clearance. Audit-bearing (I-42/I-12). Split 2026-10-07 by the operator's votes of 2026-09-28 (lazy region; writer hardened inside B-2; Baseline + YARR, then DFG, then FTL). | benchmark with JIT tiers; deny-path probe (no `CAP_JIT` -> interpreter, never RWX) |
| B-2a | **LANDED 2026-10-07 with B-2b, `271bb358`** kernel: the code Burrow becomes a reservation (demand-zero, charged once per touched page through either alias, no physical contiguity, footprint refunded by destroy); `SYS_ICACHE_SYNC` exact on an aliasing (non-PIPT) I-cache. Audit-bearing (I-42/I-32/I-7/I-12). | a 64 MiB region created for nothing and committed page by page; decommit refused on a code page; each witness RED once -- **MET**: `jit.{max_region_is_a_reservation,charges_once_per_page,decommit_refuses_code,commit_invalidates_icache,fetch_admission,icache_policy_decode,icache_aliasing_invalidates_all}`; RED R1-R4 |
| B-2b | **LANDED 2026-10-07 `271bb358`** kernel: the writer alias hardened -- independent random placement of the two aliases, the write thunk in a region born sealed (`SYS_JIT_CREATE_SEALED`, execute-only, no writer ever; voted 2026-10-07), user copies by `LDTR`/`STTR`, the debug reader refusing an execute-only leaf, and `/proc/<pid>/maps` printing a code row's addresses only for a reader with debug authority over the target (voted 2026-10-07, audit F2). With it, `SYS_LOOM_REGISTER` returns -errno (voted 2026-10-07, F5). Audit-bearing (I-12/I-42/I-39/I-13). | a syscall refuses to read an execute-only page; placement entropy measured; the sealed thunk runs and cannot be read -- **MET**, but for the entropy, which is derived from the window (about 2^34 page starts per alias), not sampled; `jit.placement_not_first_fit` pins only that the draw happens: `jit.{sealed_region,sealed_rejects,exec_alias_stays_readable,placement_not_first_fit,xonly_promoted_off_code,sealed_fill_failure_refunds}`, jit-prover step 7 (read(2) into the sealed alias -EFAULT), `devproc.{maps_code_visible,maps_code_redacted,maps_code_truncated,maps_code_trimmed,maps_code_budget_stop,debug_cover_counts_code}`, `dev9p.{wb_interrupted_flush_keeps_run,wb_server_eintr_latches}`; RED R1-R14 |
| B-2c | **LANDED 2026-10-12** JavaScriptCore on the region: the Thylacine separated-WX arm with the execute-only thunk, `jsc` taking `CAP_JIT` by its own clearance, Baseline + YARR. | the B-0 benchmark with the JIT on; the deny probe falls back to the interpreter; `ls-jsc` |
| B-2d | **LANDED 2026-10-13** JavaScriptCore's DFG on the code region (patch 0004): the DFG on at run time (FTL, BBQ, OMG still off); a thread resumes the VM's code behind an ISB (`MachineThreads::unparkCurrentThread`), because the collector and a previous JSLock holder patch code on another CPU (`dec-2026-10-13-jsc-resume-isb`, by research; BROWSER-DESIGN 7, B-2d); `build_jsc` refuses a jsc without that ISB; release range checks on the 26-bit branch encoders. Audit Fable 5.1 r1 0/1/1/2, closed (F1: the first collector-discard leg counted Baseline discards only; rebuilt). | the same benchmark with the DFG -- **MET**: SunSpider 1.0.2 68 ms all JITs / 105 ms DFG off / 346 ms denied (HVF, one run); dfg/dfg-off/dfg-deny/dfg-sync, osr, watch, gc-jettison (9 of 20 discarded) + its twin (0); REDs: no ISB -> build refused, DFG off -> dfg red, jump replacement off -> watch red |
| B-2e | **LANDED 2026-10-13** (all three sub-chunks) FTL (B3) + Wasm BBQ/OMG, split in three by the 2026-10-13 research (BROWSER-DESIGN 7, B-2e; operator votes `dec-2026-10-13-wasm-space-sync`, `dec-2026-10-13-jit-region-128`). | the same benchmark |
| B-2e1 | **LANDED 2026-10-13** JavaScriptCore's FTL on the code region (patch 0005; BBQ/OMG still off); every Wasm instance runs an ISB before exit stubs another CPU wrote (`dec-2026-10-13-wasm-plan-isb-writers`, by research); 1 MiB worker stacks; the build's ISB list (four functions, one position). Audit Fable 5.1 r1 0/0/0/3, closed. | MET: ftl/ftl-off/ftl-deny/ftl-sync, ftl-osr (one exit-stub compile for two exits), ftl-ic (functional: a no-op rewrite passes it), wasm-sync/-async, stack; SunSpider 95 ms all JITs / 68 FTL off / 107 DFG off / 342 denied: a longer benchmark is owed before an FTL gain is claimed |
| B-2e2 | **LANDED 2026-10-13** kernel: `SYS_ICACHE_SYNC_SPACE` (128, no arguments; `dec-2026-10-13-icache-sync-space`): every CPU records the space it installs at each switch, with a `DSB`; the call interrupts every other CPU whose record names the caller's space and waits, without a timeout, for each to acknowledge by ticket (`JIT-ON-WX-DESIGN.md` B-2 item 4). The GIC barrier's acknowledgement becomes a ticket for `gic_synchronize_cpu` too (an earlier barrier's late handler could satisfy a later caller). `JIT_REGION_MAX` 128 MiB. Audit-bearing (I-42/I-12/I-32). | kernel witnesses: a thread of the space on another CPU takes the interrupt, a CPU running another space takes none, a ticket is served only by a handler that read it; the call outwaits a CPU of the space holding IRQs masked; the GIC barrier still reaches every live CPU; `SYS_JIT_CREATE` takes 128 MiB and refuses one page more; each witness RED once; the SMP gate |
| B-2e3 | **LANDED 2026-10-13** JavaScriptCore: BBQ and OMG on at run time (patch 0006); `Wasm::resetInstructionCacheOnAllThreads` calls `SYS_ICACHE_SYNC_SPACE` in place of upstream's thread walk; the pool at 128 MiB; the `ref.cast` null-elision fix (with no fault handler, `maxAcceptableOffsetForNullReference` answers -1: no offset is safe); the Wasm exit stubs asked of the pool as allocations that may fail (a full pool is a `CompileError`, not a crash); `build_jsc` asks the binary for the syscall. Audit-bearing (I-42/I-12). | BBQ/OMG legs (each function reads its own tier through `callerIsBBQOrOMGCompiled` and `$vm.omgTrue`; a twin with each tier off and one denied); one call entering OMG by loop OSR; a BBQ caller reaching its callee's OMG code through the repatched call; a null `ref.cast` traps under BBQ and OMG (the macOS jsc with its fault handler off dies there instead); every stub allocation failing reads as a `CompileError`; the benchmark |
| sig | **LANDED 2026-10-13/14**: S-1 (`c0fa40fa1..37269d75a`), S-2 (`58d70f702..66a8b175a`), S-3 (`53d5ac122..cdfe2e22d`). The signal follow-up of gcpark-b (operator votes 2026-10-13 and 2026-10-14), in three sub-chunks. **S-1**: the exit wins over a kill in the final close on both last-out paths (`dec-2026-10-13-exit-wins-final-close`); ut packs every wait, so `$status` is 128 plus the signal everywhere (`dec-2026-10-13-ut-status-packed`). Audit-bearing (I-24). **S-2**: a `term` note for `SIGTERM` (`dec-2026-10-13-term-note`; I-19's note set grows) and the Linux phenotype's `kill`/`tkill`/`tgkill` through the gate Pouch's `kill` passes (`dec-2026-10-13-phenotype-kill-family`). Audit-bearing (I-19/I-26). **S-3**: `SYS_POSTNOTE` answers each refusal with its own errno (`dec-2026-10-14-postnote-errnos`), and a self-post of a fault snare ends the caller (`dec-2026-10-14-self-death-snare`); Pouch's `raise(SIGSEGV)` dies of SIGSEGV; Go sends notes. Audit-bearing (I-19/I-24/I-26/I-43). | S-1: kernel tests kill a child inside its final close, and at its start, on each last-out path and read its exit; ut reads 139 for a death by `snare:segv` in a `let x = $(...)` and in a script run by `ut FILE`. S-2: `kill(pid, SIGTERM)` reads `WTERMSIG == SIGTERM`; a phenotype `abort()` dies of `snare:abort`. S-3: `raise(SIGSEGV)` reads `WTERMSIG == SIGSEGV`; `kill` of a missing pid reads ESRCH; Go's `Signal(SIGTERM)` then `Wait` reads signal 15 |
| AS-R9 | **BACKPORTED 2026-10-19 from corona (`4c3289b1b` and its follow-ups), branch `corona/asr9-main`; LANDED on main 2026-10-19 (`107c5c1bd`, after its gate; yip 0232, option A).** A P1 against I-32: the eager charge record was settled by claim -> drop -> restore, the Burrow lock covering each step and none of the gaps, so a sibling's final drop in the window made the restore write through a freed Burrow (an extinction, or a charge planted on a reissued slot) and the freeing holder refund nothing. The record is now settled INSIDE the drop that decides finality: `burrow_unref_settled{,_in}` and `burrow_release_mapping_settled_deferred` claim in the same `v->lock` hold as the decrement and the `{0,0}` decision; `vma_free_settled_deferred` carries it into `vma_detach_range_in`'s eager-ANON whole arm. Five sites migrated (`loom.c` x2, `vma.c`, `weft.c` x2); `burrow_charge_claim` / `burrow_charge_restore` / `burrow_is_shared_out` DELETED (main's footprint `SYS_JIT_DESTROY` never used them). Audit-bearing. | `burrow.settled_drop_retains_nonfinal_charge`, `burrow.settled_drop_exact_payer`, `burrow.settled_mapping_drop_defers_free`, `burrow.unmap_failure_leaves_mapping_attached`, `burrow.unmap_interior_start_refused`; `burrow.tla` extended with the charge record (`NoRecordAfterFree`, `RefundExactlyOnce`; `burrow_buggy_claim_restore{,_ledger}.cfg` red on the old shape) + `capacity.tla` re-run (both ALL AS CLAIMED); Fable 5.1 r1 0/0/0/4 P3, all fixed. Gated on `107c5c1bd`: default, ci and UBSan suites 2005/2005, `test-fault.sh` 8/8, `ci-smp-gate.sh` N=10 on all five configs with 0 corruption (default-smp1/4 under corona's lease, default-smp8 and ubsan-smp4/8 under main's). ARCH 25.4's resource-floor row, AUDIT-TRIGGERS row 107, `sub-kernel-syscall-dispatch` and the `spec-burrow` note restate the rule as the settled drop (operator vote 2026-10-19) in a docs-only commit after the land |
| **B-3** | **IN PROGRESS** (branch `b3`; B-3a..B-3g and `env` LANDED on main 2026-10-29 at `c5451ed84`, operator vote 32). P3: the C libraries, split 2026-10-14 by six operator votes and one research-collapsed policy (BROWSER-DESIGN P3 and 9; `dec-2026-10-14-b3-raster-skia`, `-b3-fontconfig-port`, `-b3-test-bar`, `-b3-sqlite-9p-locks`, `dec-2026-10-14-native-fd-calls` (superseded by `dec-2026-10-14-fd-calls-on-astra`), `-postnote-probe-getppid`, `-b3-port-policy`): Skia, not Cairo; fontconfig ported, fonts in `/lib/font` (O-4 resolved); 9P byte-range locks with SQLite in EXCLUSIVE mode; Astra's approved native descriptor calls, extended; a POSTNOTE probe and `SYS_GETPPID`. | each library's compiled upstream tests under Pouch, each in a census; the interpreter-driven suites (SQLite's Tcl, OpenSSL's and curl's Perl, HarfBuzz's glib) listed as skipped |
| B-3a | **DONE on `b3`** (`26240e674`, the round-1 close `a422c203b`, the round-2 close). Pouch, no new ABI (patch 0051): `fsync`/`fdatasync` on `SYS_FSYNC`, `EINVAL` where nothing synchronizes; `readv`/`writev`/`preadv`/`pwritev` as ONE transfer per call (in place, or at most 128 KiB gathered) answering its count; `preadv2`/`pwritev2` without flags on them; a socket's `lseek`/`pread`/`pwrite` ESPIPE after a negative offset's EINVAL, its `fstat` S_IFSOCK on a devno the kernel never issues. Round 1 (Opus fallback): 1 P0 (the draft assumed a 1 MiB kernel transfer; the kernel moves at most 128 KiB, 9P less) + 1 P2 + 9 P3, closed or enqueued; round 2 (Opus fallback) clean, its 6 P3s closed (repo `memory/audit_b3a_closed_list.md`). | `pouch-hello-fd` (fsync, fsync-sock, writev, writev-atomic, readv, heap, iov-errnos, v2, sock-seek, sock-fstat): the first nine RED on the old libc (ENOSYS x7, EBADF, EIO); `v2` and the exact `st_dev` RED on a patch with those two fixes reverted; all ten green; suite 2000/2000 |
| B-3b | **DONE on `b3`**, pulled forward ahead of B-3g because B-3e needed `dup` (`c79b432e6`, `18ab519ac`, `a64094930`; the round-1 close with vote 6, `8de547e9b`; the round-2 close, `f5f482144`; witness fixes `778de0c74`, `e8d50af51`, `3dc67588f`). Three audit rounds: 1 and 2 Opus on Opus (0/0/1/10, then 0/0/0/7); 3 Fable 5.1 over the whole chain (2026-10-21, 0/0/0/2, both fixed: a pipe2 interleaving no harness case covered, now two cases and a mutant; a dispatch-dossier paragraph naming the old callee). Device: the suite on the default image of `f5f482144` (2004/2004, test-fault 8/8) and `ls-descriptors` on the CI image; every kernel and Pouch sabotage set went red at its predicted legs (K1-K3, P1-P4), and on the CI image the C1, C2 and S1 sabotages turned the four witnesses red. `dup` took libxml2 from 4 to 7 of 23; it reached 23 of 23 with B-3e. Kernel + Pouch: Astra's operator-approved native descriptor calls (`SYS_HANDLE_FLAGS_GET`/`_SET`, `SYS_HANDLE_DUP_TO`; her chain `3320e0d00`, `0eed6905e`, `2e2ba81b9`, `238891f9c`) brought onto main with her authorship and renumbered 129-131 (`dec-2026-10-14-fd-calls-on-astra`, superseding the two-call shape), extended with a lowest-at-or-above dup flag (`F_DUPFD`) and the access-mode/nonblock/append bits (`F_GETFL`); Pouch `fcntl`, `dup`/`dup2`/`dup3`; the `SYS_POSTNOTE` empty-name probe; `SYS_GETPPID`; the phenotype's `F_SETFL`/`F_GETFL` O_APPEND fix (OPEN-BUGS); `SYS_PREAD`/`SYS_PWRITE` answering `-T_E_FAULT` for a bad buffer, as their unpositioned twins do (OPEN-BUGS, B-3a round 2). Audit-bearing. | kernel tests + `pouch-hello-fd` legs, each RED once; a Fable round over the whole chain |
| B-3c | **DONE on `b3`** (`57be74889` + its close): ICU's compiled tests (`cintltst`, `intltest`), cross-built against the browser's static ICU and baked under `/var/icu_tests` by `CHUNK_LIBTESTS` (`THYLACINE_BAKE_LIBS=1`; upstream's `QNX_TARGET` data-root switch, no ICU patch; `test/testdata/out` 1777, where cintltst writes its scratch file); file data by `U_HAVE_MMAP=0`; `iotest` not built (needs icuio). Deviation from the vote's wording: the verdict is checked by the `ls-libs` gate, not a joey census line, because a full ICU run is minutes long and joey's census runs at every boot. | `tools/interactive/ls-libs.exp` on the CI image: cintltst `[All tests passed successfully...]` and intltest `OK: All tests passed without error.`, each with exit 0 (118 s with boot); RED control (the data package renamed away): cintltst exit 1, intltest exit 65 |
| B-3d | **DONE on `b3`** (`07ccb0eec`, `682759387` + its close): libpng 1.6.59, libjpeg-turbo 3.2.0, libwebp 1.6.0, built static by `cmake_lib` and baked under `/var/lib_tests` with their tests (`THYLACINE_BAKE_LIBS=1`). Each CTest list is translated for the device by `tools/libtests-manifest.py`, which refuses what it cannot carry, and run by the native `muster`; libpng's port patch 0001 links its tests to the static library (CMP0164). libwebp registers no tests: 14 checks in `tools/libtests-webp.json`, its lossy ones pinned to SHA-256s of the reference build, because upstream's `test_ref.ppm` has been 1 off since 0.5.0. Skipped: libwebp's shell-driven test-vector repository (not in the tarball). Deviation as in B-3c: the `ls-libs` gate checks the verdict, not a joey census line. | `ls-libs` on the CI image: libpng 37 of 37, libjpeg-turbo 332 of 332, libwebp 14 of 14, each exit 0, with both ICU legs (262 s with boot); RED (one input broken per codec): exactly the failures upstream's CTest predicts on a native build -- `pngtest-png-3`; three libjpeg-turbo `-cmp` tests; `dwebp-ref-sha256` -- the ICU legs green |
| B-3e | **DONE on `b3`** (`2a49c446c`, `d82cb6b61`): libxml2 2.15.4 static with the W3C XML conformance suite as `xmlconf/`, as upstream's CI builds it; its whole CTest list (23) translated (port patch 0001 restores the two CMake scripts the tarball omits). The device run of 05:09Z passed ICU and the codecs and 4 of libxml2's 23; the 19 others meet two platform gaps -- Pouch's plain `dup` is ENOSYS (libxml2 dups every file it opens; B-3b's descriptor calls, pulled forward) and a directory the user makes on the pool is not writable by it (being localized) -- both in OPEN-BUGS. With B-3b's `dup`, libxml2 passes 7 of 23 on the CI image of `f5f482144`. Two operator votes of 2026-10-18 decide the rest. (1) runtest and the script and catalog tests write under pool trees, where a user's create is owned by system: the kernel now refuses a create by anyone outside a 9P session's two ends, and the pool's three 1777 trees go (`dec-2026-10-18-create-speaks-for-a-session-end`, IDENTITY-DESIGN 9.7 M7); and since no create applied a mask, two votes of 2026-10-19 bound every create's mode by its directory, as Plan 9 does, and give each Proc a umask (`SYS_UMASK` = 133; `dec-2026-10-19-create-mode-bound-and-umask`, M8). (2) testparser stopped at the Pouch heap's VMA ceiling, one VMA per small-object group with PROC_VMA_MAX 65536: the kernel now merges adjacent anonymous mappings (`dec-2026-10-18-anon-mapping-merge`, ARCH 6.5; `b748d309f`..`da99e6c8e`, holotype round 1 0/0/0/4, all fixed), and testparser passes on the device. (3) The gate's seventh `bind -bc` layer met the mount table's 32 entries: three votes of 2026-10-19 make the table dynamic in Plan 9's Mhead/Mount shape under a DoS cap of 1024 entries (`dec-2026-10-19-mount-table-dynamic`, ARCH 9.1; `0ef2b7a39`, built and green since lease 3), give SYS_MOUNT and SYS_UNMOUNT an errno per refusal (`dec-2026-10-19-mount-errnos`), and give a created file its directory's group (F-5; `dec-2026-10-19-create-group-from-parent`). Lease 5 (CI image of `1cef21e51`, b3 over main's AS-R9): suite 2044/2044, test-fault 8/8, ls-libs libxml2 22 of 23. runtest's path fix (`1c9158633`) held. Its one error was the threads section's `pthread_create` (500 rounds of 7 created and joined threads), refused at the thread cap, because an exited peer thread was never reaped while its Proc lived (OPEN-BUGS 10-19 15:03Z). Aux's in-Proc reap (`e7d6f2f47`, on main as `c8461f530`, merged into b3) fixed it: on the CI image of `e4a0cfded` (2026-10-20), `ls-libs` passes all eight libraries and libxml2 23 of 23. FreeType's issue-1441 belongs to B-3f (OPEN-BUGS 10-15). | `ls-libs` on the CI image: libxml2 23 of 23, exit 0, with the ICU and codec legs; native host build 23/23 and the translated list 23/23 against a pruned copy of the device's files first |
| B-3f | **DONE on `b3`** (`826135e83`, `11277232a` + its close): FreeType 2.15.0 and HarfBuzz 14.6.0, built static through meson (pinned 1.12.1, run from its tarball) by `meson_lib`, FreeType twice around HarfBuzz as distributions build it, and baked under `/var/lib_tests` with their tests (`THYLACINE_BAKE_LIBS=1`). The translator takes meson's test list (`meson introspect --tests`); muster gains per-test `env` and meson's TAP verdict. The first device run failed FreeType's issue-1441 (`FT_Err_Cannot_Open_Resource`): its two fonts come from a target only the test depends on, which `meson test` builds and the cross build did not; the build now builds each tree's `meson-test-prereq`, and the translator refuses a test whose depends are not built or not staged. issue-1063's font (`[cache.ftfont]`) grants no licence, so an image baked with the library tests is never published. Skipped per `dec-2026-10-14-b3-test-bar`: HarfBuzz's GLib suites (`test/api`, `test/shape`, `test/subset`; `hb-shape` and `hb-subset` are built only with GLib, so the first bar, hb-shape over `test/shape`, was corrected to the compiled lists) and five Python checks of its source tree. | `ls-libs` on the CI image of `11277232a`: freetype 5 of 5, harfbuzz 76 of 76, each exit 0, with ICU and the codecs green and libxml2 22 of 23 (runtest: aux's thread-reap P1, B-3e); RED (three inputs broken): exactly the failures a native `meson test` of the same pins predicts -- varc, issue-1441 (the mixed font over the Latin one: "wrong Cyrillic, unreachable, or small-cap style"), `repacker-fuzzer-chunk-0` (`assert(blob)`); restored, green |
| B-3f' | **DONE on `b3`** (`8ff107f18` scripture, `3d1562eec` kernel, `3711c0750` Pouch, `105e26cfc` round 1, `e47fccce8` dossiers; operator vote 2026-10-20): the native `SYS_READLINK` (135) and `SYS_LSTAT` (136); Pouch's `lstat`/`fstatat(AT_SYMLINK_NOFOLLOW)`/`readlink` on them, `O_NOFOLLOW`/`O_PATH`/`O_DIRECTORY`, `lchmod` refusing a link. Pouch was written on the premise that there are no symlinks (G11), which D-1 ended. Holotype round 1 (Fable 5.1) 0/0/0/4. On the CI images of `16419a1ce` and `8f1871877`: suite 2046/2046 with both kernel tests, `pouch-hello-links` 10/10; on a sabotaged kernel exactly `lstat` and `readlink-trunc` fail while the suite stays green; without 0059 all ten fail. Round 1's F2 guard cannot fire until `SYS_FSTAT` answers `EBADF` (raw-open round 1 F1, the next chunk); the Go fork's `os.Lstat` is open (OPEN-BUGS 10-20). | kernel tests; a Pouch census on real links, each leg RED on the old libc and the kernel's legs RED on a sabotaged kernel; audit closed |
| raw-open | **DONE on `b3`** (`550d138e1`, `16419a1ce` dossiers, `8f1871877` round 1; OPEN-BUGS 10-15 O-4, from the B-3b audit's round 2; P2): musl's raw opens (the `sys_open` family) sent Linux's arguments to the native `SYS_OPEN` (65), so no time zone file, locale file or message catalog ever loaded; patch 0060 routes them through `openat`'s translation (`__pouch_sys_open`), `__map_file` maps `MAP_PRIVATE` (Pouch has no shared file mapping), and 0023's stdio openers go back to `sys_open`. Host harness `pouch-raw-open` (38 checks, 13 mutants, all refused); the fixture checked against macOS's and musl's own time zone code. Holotype round 1 (Fable 5.1) 0/0/0/2: the hidden `__fstat` (F2); F1, `fstat` answering EIO for a dead descriptor, is the next chunk. On the CI image of `16419a1ce`: `pouch-hello-tz` 5/5; without 0060 `tz-file`, `tz-map`, `tz-unmap` and `tz-reload` fail (the zone reads as UTC, no map row) and the `tz-posix` control passes; `8f1871877` green again. | `pouch-hello-tz` census; red without 0060 on its four file legs, the `tz-posix` control green |
| fstat EBADF | **DONE on `b3`** (`2bb84a736`, `cffe41eff` dossiers, `52a1a64c5` round 1; raw-open round 1 F1, ERRORS.md ER-2): `SYS_FSTAT` answered a bare -1 for every refusal, which Pouch read as EIO and the Linux phenotype and Go as EPERM, so a dead descriptor never read EBADF and B-3f' round 1's F2 guard could not fire. The kernel answers `-T_E_BADF` for a handle that names no Spoor and `-T_E_FAULT` for the destination. A Dev's errno is mapped as `stat` maps it, except that a Dev's EBADF reads EIO, because the handle is live. Pouch's `fstat` passes the answer through (0061). Its tty ioctls answer EBADF for a dead descriptor, ENOTTY for a live one that is not a terminal, and EFAULT for a terminal given a NULL argument, which is Linux's order, and `isatty` keeps the EBADF. Host checker `pouch-fstat-ebadf`: 52 cases at -O0 and -O2, 8 mutants, all refused. Holotype round 1 (Fable 5.1): 0/0/1/2 plus 3 self-found, all fixed or documented. Its F1 was a 9P server's EBADF passing for a dead descriptor. The same class on read, write, fsync, path lookups and attach is OPEN-BUGS 10-20 09:39Z. On the CI image of `e4a0cfded`, built with the libraries: suite 2054/2054 with `syscall.fstat_errnos`, `pouch-hello-fd` 19/19. With `SYS_FSTAT` back to its bare -1, exactly `syscall.fstat_errnos` fails. With that test unregistered, exactly `fstat-ebadf` (errno 5) and `isatty-ebadf` (errno 25) fail. Without 0061, `isatty-ebadf` fails alone. The tip is green again after. | `pouch-hello-fd` `fstat-ebadf` + `isatty-ebadf`: RED on the old kernel (both) and on a libc without 0061 (`isatty-ebadf`); kernel test `syscall.fstat_errnos` RED on the old kernel |
| B-3g | **DONE on `b3`** (lease 5, 2026-10-22, green on `82543a4cf`): fontconfig 2.18.3 with libxml2 runs its 16 compiled tests and the cache checks on the device, and G12, the time setter, is pulled forward for it (operator vote 17 of 2026-10-22, `dec-2026-10-22-g12-pulled-forward`: fontconfig's `test_bz106632` runs unmodified, and its `cp -a` needs one). `SYS_WSTAT` sets atime and mtime with four bits that mirror 9P's and answers an errno per refusal (vote 18, `dec-2026-10-22-wstat-times`; G12-a `6ea3bf9ba`, `68c0e44c1`: write permission admits only the touch; `ccf7b8db7`: the mask is checked before x6 is read, self-found on the device after the round). Pouch 0063 (G12-b, `4fcdb2e04`, `597dc6b88`): `utimensat` and every musl time setter above it, `__syscall7`, chmod's refusal as `EPERM`; `tools/test-pouch-times.py` (61 checks at -O0 and -O2, 26 mutants, plus the patched files compiled as musl builds them). The vivarium's Linux `utimensat` (`0639be986`) on a privately resolved file. G12-c: libthyla-rs `fs::FileTimes`, `File::set_times`, `fs::set_times`; native `touch` (`-a -m -c -r -t -d`) and `cp -p`/`-a` with an identity same-file check (`7b77d9ad3`). G12-d: the Go fork's `os.Chtimes`, `syscall.UtimesNano`/`Utimes`/`Futimes` over `syscall7`, landed with Lstat/Readlink on go-thylacine master as `3065caf`, and `02a4b74` (one lstat of "/" decides whether the kernel has the link calls: a kernel without them answers a bare -1, not ENOSYS). G12-e: the device legs (`pouch-hello-times`, go-fs `chtimes`, `viv-run`'s busybox legs, `ls-3b` (g)-(k)). Native `env` sets variables for a command and execs it (`e8aadaa43`; manual section The Environment). Holotype round 1 (Fable 5.1) 0/0/0/5 (`b9f5096e4`). Device (lease 5): green #6 on the CI image with the libraries baked -- the suite 2079/2079, joey's `pouch-hello-times` and go-fs, `ls-libs` (muster 16/16, the cache legs), `ls-3b`, `viv-run`; ten sabotaged builds each red at their own leg (red-f1c, red-vt, red-k1, red-k2, red-g, red-s, red-fc, red-env1..3). Five boots each stopped at a new defect, each fixed at its layer (`15febfadf`, `ccf7b8db7`, `2da48e015`, `13cefd7f2`, `e8aadaa43`); the reds found two in their own setup (`82543a4cf` a test fixture leak, `5ab75913b` the pool sized without the data bakes). Stratum, landed on its main as `925cfc2` (73 commits on `7dd103d`, 2026-10-28): directory mtime and ctime stamped on create and unlink (`af7f8a5`), Tsetattr's time bits (`1d8bfc0`, `eb71d99`), `janus_serve_loop` never closes a socket under `accept()` (`7e846e9`), and the bootstrap wedge (`dd0b772`: since CF-4 B a near-full commit could not reuse the previous commit's retired nodes, failed with STM_ENOSPC and wedged the filesystem), with the fixes from its thirteen review rounds (Fable 5.1 for rounds 1-4, then Opus 5.5; the last clean, its P3s in `4678391`) and the create throughput re-taken at the tip (`925cfc2`: unlink and recreate about 6% slower than at `647f74a`, from the freed-inode record cleanup). Stratum's suite at the tip: 78/78 three times (lease 6). Lease 5 ran before the wedge fix; the device suite was green again on the series at `3f15422` under the `/env` WIP (2026-10-28), and the landed tip's device run is the `/env` commit's lease (2026-10-29, the CI image with the libraries over `925cfc2`): the suite 2084/2084, `ls-libs` (22 legs; every muster run complete, fontconfig 16/16), `ls-3b` and `manual`. The Larder's header and design said a create never moves the parent's `si_cvers`; corrected for the best-effort stamp (`44910a1b9`). Open, owned: FID-LIFECYCLE's handle-less cached open refuses a metadata change (vote 20: keep the walk fid), a time set overwritten by another open's write-behind (round F3). Earlier: lease 4 (`d713c22d2`) proved 0062; the fontconfig build, `test_d1f48f11` not run (vote 2026-10-21), no system font cache, the upstream layout with `/lib/font` (votes 2026-10-21). | fc-match against the fixed font set |
| env | **DONE on `b3`** (`e3ba2a540`, 2026-10-29): the three operator votes on `/env`, between B-3g and B-3h (`dec-2026-10-22-env-bind-at-open-sequenced`, `dec-2026-10-22-unknown-syscall-enosys`, `dec-2026-10-28-ut-unset-env`). **Vote 19**: an open `/env/NAME` acts on its opener's environment -- open and create take a reference on the opener's Env into the Spoor, held exactly while it is open, so a handle passed to a child or kept past the opener's exit still names it; the directory (walk, readdir, unlink, create by name) is always the caller's; an unopened entry carries the devno of the Env that resolved it and fails clean in another; `Dev.no_file_mapping` (devenv) refuses every file mapping (`ENODEV`; an executable one meets the exec floor's `EPERM` first), so only handles, mount entries and Loom registrations hold an Env. **Vote 21**: an unknown syscall answers `ENOSYS` (38), not a bare -1; V-1b asks getpid. **Vote 31**: ut's `unset` also removes the name from the shell's own `/env`. Two Opus rounds (Fable out): r1 1/0/1/5, r2 0/0/0/10; the lease found one more (L1, the exec-floor order). Tracked: devenv's refusals answer EIO (an errno channel, ESTALE after vote 28); the Image-cache class. | kernel tests `devenv.*` (5) and `syscall.dispatch_unknown`, each run both ways (mutants M1-M5b); ls-3b legs (o), envunfr, envunnx; manual.exp leg (g) |
| spawn-env | **DONE on `b3`** (`3db0e350d`, 2026-10-29; operator vote 33, `Backport env-a+env-c`): corona's vote-28 spawn environment tail, backported from `corona/async-memory` (env-a `7bf17edb5`, `24e245c26`, `3d6a29fb7`, `530ddd916`; env-c `a2693024e`, `d09c5f7fe`, `fd0692af2`, `e7b8d112f`, each `-x`; corona's journal-only `2805c8d4f` skipped) instead of merging that whole branch (618 commits and its 336 MB `work/` tree). `SYS_SPAWN_FULL_ARGV`'s ext bit 2 (`SPAWN_EXT_ENV`) names the child's whole environment; the spawner builds it (`env_from_block`) after every gate and the cwd, so a refusal makes no child, and the child is forked with no environment (the kernel-internal `RFCENVG`), so the spawner's is never visible in it, and its thunk adopts the built group (`env_install`) before exec projects it. A name `/env` refuses (`.` and `..` among them) fails the spawn with EINVAL. Bit 1 (aux's `SPAWN_EXT_THREADS`) is not on `b3`: it is refused, and every thread-tail leg, mirror and sentence was dropped. Pouch 0064 (corona's b3-rebased copy) makes `posix_spawn`'s envp the child's whole environment, a NULL envp an empty one; `Command::env`/`env_remove`/`env_clear` send the tail. Pouch's `__pouch_env_init` (0025) leaves out of `environ` what the tail cannot carry. Audited Opus-on-Opus in two rounds (0/0/2/5, then a clean 0/0/1/5); the spawn staging's memory charge is tracked in OPEN-BUGS. Green on the final tree (lease 2026-10-29 10:38-10:51Z, over Stratum `925cfc2`): ci bake with the libraries, the suite, ls-3b, manual and ls-libs; mutants E1-E4 each red at their own leg. | kernel tests `spawn_env.*` (4) and the validate leg; joey `probe_spawn_env` (boot-fatal) and `probe_spawn_cwd`'s derived bit; coreutil-smoke's `Command::env` legs; pouch-hello-spawn test 3; `tools/test-pouch-env-init.py` (0025's filter over a mocked `/env`, mutants eq and nul); `tools/check-flag-words.py`'s rfork word; mutants E1 (tail offset), E2 (no install), E3 (no `RFCENVG`), E4 (no discard on a failed spawn) |
| B-3h | **DONE on `main`.** Stratum's lock table takes POSIX ranges; kernel + Pouch: the 9P `Tlock`/`Tgetlock` client, `SYS_FILE_LOCK` naming its owner (the open file, or the Proc's descriptor table for POSIX `F_SETLK`; operator votes 34 and 35, `dec-2026-10-29-b3h-file-locks`, ARCH 9.6.11), lock-to-unlock consistency in dev9p, Pouch `fcntl` locks (`F_SETLK`/`F_SETLKW`/`F_GETLK`, `F_OFD_*`) and `flock`. Audit-bearing. **All four parts boot green on `b3h` at `5711f3c3e` (2026-11-03): suite 2156/2156, 16 lock probe legs on real Stratum, joey's probe; Stratum's tree that lands: whole ctest 78/78 under -Werror, 10 lock cfgs (8 buggy violated, 2 clean), 16 sabotages red. 116 kernel mutants: 111 red by name, 4 extinct inside their legs, 1 equivalent and replaced. Six Opus audit rounds, the last clean (`67bbc1618`). Stratum's half landed as `f73ab80` on its `main`. Landed on `main` by operator vote 41 after the 20-boot SMP subset (`default-smp4` and `ubsan-smp4`, each 10/10, 0 corruption) and a final suite 2156/2156 over `f73ab80`, on 2026-11-03. Not run, under the operator's hold on the full CI gate: the full SMP matrix, the interactive fleet, the sanitizer matrix.** | two Procs contending against Stratum's lock table |
| B-3i | **DONE on `b3i`** (`cae94049a`, `a9ddbd14b`, `28de55efc` + its close): SQLite 3.55.0 on the unix VFS over B-3h's locks, built by upstream's configure and Makefile, no patch. The browser's library opens in EXCLUSIVE mode and maps no file (`dec-2026-10-14-b3-sqlite-9p-locks`); the tests' own is upstream's default. `tools/sqlite-testlist.py` reads the `fuzztest` and `mptest` recipes out of `main.mk` and stops the build when a recipe changes. Not run, and listed so: `mptester`'s two WAL runs, which need a `-shm` file shared between processes. The first device run (2026-12-22, `2890cf60e`) passed 17 of 19: `speedtest1` lost the temporary file it had unlinked and held open, because Stratum freed an inode with its last name. Stratum keeps it now until the last open handle is closed (vote 69). | `ls-libs` on the CI image of `281e5df04`: 19 of 19 (`fuzzcheck` on eight databases, `sessionfuzz`, `mptester` under three journals, `speedtest1` with its output held to a native build's digest, the two locking-mode programs) |
| B-3j | **On `main` since 2026-12-25 (`1a0fb5b7f`)**: OpenSSL 3.5.10, static, by upstream's Configure (CPU features by `getauxval`); its compiled C tests from upstream's own list. Since `57f6eaf73` it is built without IPv6 until the system has it (vote 228). Owed: `ls-libs` on an image of that commit. | 463 of 464 tests on the device (`a30d50e40`); the one asked for an IPv6 socket |
| B-3k | **Internet sockets LANDED on 2026-12-25 (`1a0fb5b7f`, vote 230)**: a socket is a kernel descriptor on netd's `/net/tcp/socket` or `/net/udp/socket` (Pouch patches 0079 to 0082), so `poll`, `select`, `dup`, `fcntl` and close-on-exec are the kernel's own, and their number is the handle table's; netd keeps its leases, its card and its fids in bounds. **The rest LANDED on 2026-12-26 (`57f6eaf73`)**: an AF_UNIX socket by name is a plain descriptor (vote 219, patch 0084); one kernel call reads or writes several buffers (vote 225, `SYS_VECTOR_IO`, patch 0085); a netd that dies is started again and the mount of `/net` finds it (vote 226); every kernel build adds up the kernel stack. Owed: `pthread_cancel` of a thread that waits in the kernel (the note `threadint` is in; the library's half waits for vote 233), the held-pages limit of a ring (vote 231, after the memory accounts). | Host gate 393 legs; boot 3,051 of 3,051; fourteen scenarios, `net-again`, `net-again-boot`, `net-refused`, `net-reset`, `srv-connect-gate`, `service-wire` and `ls-descriptors` among them |
| B-3l | **LANDED on 2026-12-25 (`a30d50e40`)**: libpsl 0.23.3 and curl 8.24.0 over B-3j's OpenSSL, built static by upstream's configure with the protocols file, http and https alone; no curl patch. `getaddrinfo` asks netd's `/net/dns` (Pouch patch 0083), which now says why it has no address: ETIMEDOUT, EIO, ENETUNREACH and EOPNOTSUPP are errors, an empty answer is "no such name"; only the server that was asked is heard (smoltcp patch 0008). curl's compiled unit tests are translated for the device by `tools/curl-testlist.py`; eight that check nothing in this build are left out by name and hash (`usr/ports/curl/tests/hollow.txt`). A test's own directory has to lie in one its user may write: `tools/check-libtests-writes.py` asks that of every manifest at the bake (108 of curl's 113 had been refused on the device). Audit rounds 1 (0/0/3/12) and 2 (0/0/1/8), Opus on Opus, all cured. | libpsl 5 of 5 and curl 113 of 113 on the device (`6b8346018`, boot 2,962 of 2,962); `ls-curl`: https from the device with a CA of its own, refusals by code, cookies, eight at once, `curl-embed` (what WebKit does with the library) |
| **B-4** | P2: **the kernel half and the Pouch half LANDED on 2026-12-24, WebKit's half on 2026-12-25 (owner leda)** (`docs/BROWSER-IPC-DESIGN.md`, `dec-2026-12-22-b4-hypha-waterhole`, `dec-2026-12-22-b4-no-loop-rule`, `dec-2026-12-22-b4-confinement`; twenty-three operator votes). The first piece of Mycelium: the hypha (messages), the waterhole (shared memory as a file), offer and claim (how either crosses; I-4 reworded), `SPAWN_EXT_ROOT` (a child born with a given root, or with none and then confined). Syscalls 142-145. Pouch has `socketpair(AF_UNIX)`, `sendmsg` and `recvmsg` on it without `SCM_RIGHTS` (vote 20), and `memfd_create` over them (patch 0073). `view` and `gallery` decode pictures in a confined process (`view-decode`); `mycelium-probe` asks at every boot what such a process can reach. Modelled in `specs/mycelium.tla`, `specs/hypha.tla`, `specs/handles.tla` and four Loom models. Audit rounds 1 to 8, the last one clean. **WebKit's half is patches 0007 and 0008** (`usr/ports/webkit`). 0007 is in WTF: the generic run loop also waits on descriptors, and the four native calls. `jsc` is built with it and passes `ls-jsc` on the device. 0008 is the `Connection`, the `Semaphore` and `SharedMemory`; nothing builds it before WebCore is here (B-5). Both run on Linux over a stand-in for the calls: WebKit's own tests of messages, 189 of ours and 13 of the run loop, plain and under the address, undefined-behaviour and thread sanitizers, with 224 planted faults, each naming its test (2026-12-25); audit rounds 16 to 24. What waits for B-5 is listed in the design's section 12. Audit-bearing (I-4, I-32). | two-process message + shared-bitmap witness |
| **B-5** | **LANDED 2026-12-30 `174cbcd03`** (off by default, not confined: that is B-6's). WebCore + WebKit2 headless, `PORT=Thylacine` modelled on PlayStation: patches 0009 to 0012 over `webkitgtk-2.54.6`, `tools/build.sh webkit`, `/webkit/pagepaint`, baked by `THYLACINE_BAKE_WEBKIT=1`. P5 (EGL), read: the port paints with Skia on the CPU, so EGL and GLES are there to link against and no more. O-2 (which WebKit line to track), measured: the pin is on the stable line `webkitglib/2.54`. Audit, Opus 5.6 on Opus 5.6: r1 0/2/7/6, r2 0/3/9/4, r3 0/1/3/7, closed. | MET: `ls-webkit` paints a page on the device and a judge looks at the picture; `ls-jsc`, `ls-libs`, `ls-curl` |
| **B-6, the engine's half** | **LANDED 2027-01-01 `892b650c4`** (off by default, no window yet). Patch 0013: a page's process is born confined in the fonts' directory, the network's in a root of four things that the browser puts together, both without an environment and with one capability, random numbers (`CAP_CSPRNG_READ`); the browser reads local pages for them and decides which website a process may speak for; memory and work under way have limits for each site and connection. Kernel: `SYS_CHROOT` and `SYS_PIVOT_ROOT` take an opened directory. Tests in `usr/ports/webkit/tests/linux`. Audit: fourteen rounds, the last 0/0/0/3. | MET: on Linux every walk is right and every planted fault is seen; on the device `ls-webkit`, `ls-jsc`, `ls-curl` |
| **B-6b, the window** | **LANDED 2027-01-01 `18e86c409`** (off by default). `usr/boosty` and patch 0014: a line of tabs, an address line and a page in one tile; `boosty` is on the shell's search list. The address line is the browser's alone, keys go to the page that it names, and every request of the user's has one owner and one end. No menu, dialogs, clipboard or downloads yet (0015, 0016). Tests in `usr/ports/webkit/tests/linux/windowtest.sh`. Audit: eight rounds, the last 0/0/3/1. | on Linux every run is right and every planted fault is seen; on the device `ls-webkit`: 2027-01-01, and with it ls-jsc, ergo-1 and ls-halcyon-boosty, the browser in a tile of Halcyon |
| **B-6d, B-6e, tabs and what passes through them** | **LANDED 2027-01-01 `2fd59d858`** (off by default). Patches 0015 and 0016: tabs behind fall asleep when memory is short, a memory account for each page's process, questions and lists of a page, a finder, downloads and chosen files, the browser's own clipboard, dragging within a page. Tests in `usr/ports/webkit/tests/linux/windowtest.sh`. Audit: five rounds, the last 0/0/3/12. | on Linux every run is right and every planted fault is seen; on the device: the host gate, the whole boot, ls-webkit, ls-jsc, ergo-1, ls-halcyon-boosty, and ls-halcyon-session-boosty with 70 tabs |
| **B-6, the end of a helper** | **LANDED 2027-01-01 `77c564006`** (off by default). Patch 0017: a helper closes its stores and then ends all its threads at once. Patch 0018: no list of other servers on the disk (Alt-Svc), and the old one goes. Tests `helperexit.sh`, `littertest.sh` and the run `keeps-no-list` in `usr/ports/webkit/tests/linux`. | Linux: 0 falls in 400 ends, 24 before; no list and no leftover in any home; on the device: the host gate, the whole boot, `ls-webkit`, `ls-jsc`, `ergo-1` and both window scenarios, one with 70 tabs |
| **B-6, places and flow** | **LANDED 2027-01-01 `daafbdb50`** (off by default). Patches 0019 to 0024: one queue for the places of HTTP and WebSockets with shares for processes, tabs and servers; WebSockets that open beside each other and end with their page; a worker's file that waits for its user without filling the memory; curl rests when nobody takes what it brings. Runs `loads-*`, `sockets-*`, `saves-worker-*` in `usr/ports/webkit/tests/linux`. | Linux: 427 runs of round 235 right, every planted fault seen (one by a run written after the round) but two precautions that no run can show; on the device: the whole set, with four WebSockets answered beside a silent server, a worker's file of 150 MB whole in ~/downloads, and 70 tabs |
| **B-6, a worker's pieces and open answers** | **LANDED 2027-01-01 `4d76e3538`** (off by default). Patch 0025: a service worker has at most eight pieces of one MiB of an answer on their way and reads on when the disk or the page has taken them; a whole answer outlives its worker. Patch 0026: a page that reads an answer which stays open gets what has come as soon as it asks. Runs `loads-served-*`, `loads-open*`, `saves-worker-*` in `usr/ports/webkit/tests/linux`. | Linux: 439 runs of round 239 right, every planted fault seen but the one of a forged picture, which has no run there; on the device: the whole set, with an answer over TLS that stays open read to its last byte, a worker's file of 150 MB whole in ~/downloads, and 70 tabs |
| **B-6** | **IN PROGRESS.** The chrome on Tapestry; P6; the constructed namespaces with deny-path probes. On `main`: the kernel half of the confined engine (operator vote 247, 2026-12-31): `SYS_MOUNT` takes every member of a union, so `/lib/font` and the certificates reach a page's and the network's process whole, and `SPAWN_ROOT_CONFINED` gives a confined child its root at birth. Audit, Opus 5.6 on Opus 5.6: r1 1/0/2/3, r2 0/0/2/7, r3 0/0/0/5, closed. Next: the engine's own half, the window, the tabs. | a TLS page in a tile; content Proc proven unable to open `/net` |
| **B-7** | Hardening, fuzz posture, the owed invariant ENFORCED, the Operator's Manual section. | arc close |
| **R** | **aux**: Rust `std` for Thylacine, the crate tail, then Servo. Brief: `docs/handoffs/041-rust-std-track-to-aux.md`. aux's design `docs/RUST-STD-DESIGN.md` was RATIFIED by the operator 2026-09-21 (on `aux-3` @`4cce758d`, not yet on `main`): target `aarch64-unknown-thylacine`, family unix over Pouch; and **O-5 decided: `std`-on-Pouch is a sanctioned THIRD substrate for new first-party programs, not ports only** -- an ARCHITECTURE 3.5 amendment that main owes. R-0 (the target JSON, the `libc` module, the `std` arms) is in progress; it consumes Pouch 0033/0034/0035 from `main`. | a `std` hello built by cargo and run on the device |

## Exit criteria status

- [ ] A page loads over TLS from the network and renders in a Halcyon tile.
- [x] JavaScript runs with a JIT under strict W^X (no RWX page ever exists). Met at B-2c for the Baseline
  and regexp JITs, at B-2d for the DFG, at B-2e1 for the FTL, at B-2e3 for Wasm's BBQ and OMG: every
  JavaScriptCore tier now runs on the one sealed region.
- [ ] A content Proc cannot name `/net`, `/srv`, `/proc` or `/dev` (deny-path probe).
- [ ] The owed section-28 invariant is allocated, then ENFORCED.
- [ ] The Operator's Manual has a browser section.

## Trip hazards

- **Effort is `xhigh`, by the operator's vote, for the whole arc.** Say so in
  every audit-bearing commit body; do not re-ask.
- **The permission surface is `burrow_protect` under a mint-time ceiling (ARCH
  6.5, ratified 2026-09-23; BUILT at B-1a as `SYS_BURROW_PROTECT` 125, with
  `SYS_BURROW_RESERVE` 124), not `mprotect`.** X is never a target of it and no
  capability gates it -- do not add either. The native detach is the
  range form since B-1a': one `burrow_detach(vaddr, length)` removes every
  mapping and piece under the range, holes included; an empty range answers 0.
- **`SYS_WEFT_SHARE` is gated to the driver tier on purpose** (Weft-7 F1,
  `kernel/syscall.c`). Read that audit before proposing to lift it.
- **Thylacine links statically BY DEFAULT; `dlopen` arrives with B-1d as an
  opt-in dynamic link against `libc.so`** (ARCH 6.5 "Dynamic loading"). WebKit
  is LGPLv2: keep the build reproducible from published source so LGPL
  section 6 is met.
- **Swift is entering WebKit** (`ENABLE_BACK_FORWARD_LIST_SWIFT`; OFF when
  cross-compiling). Pin it OFF explicitly and watch for it becoming mandatory.
- **WebKit cannot be built on thyla-pi** (1.5-2 GB per unified job). Host only.
- **Never claim a research fact from memory.** The design's section 13 marks
  what was verified in source; five items are flagged unverified, and the
  first of them (every JSC writer uses `performJITMemcpy`) is B-2's first job.

## References

`docs/BROWSER-DESIGN.md`; `vault/record/decisions/dec-2026-09-21-browser-engine-order.md`;
`docs/NOVEL.md` ("The browser as a capability graph", "Mycelium", "JIT-as-a-capability");
`docs/JIT-ON-WX-DESIGN.md`; `docs/LLVM-DESIGN.md` (the C++ runtime, CL-2/CL-3);
`docs/POUCH-DESIGN.md` section 8 (memory); `usr/lib/thylajit/thyla_jit.h`.
