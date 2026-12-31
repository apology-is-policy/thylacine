---
id: view-seams
type: view
title: "Seam registry — the debt inbox"
query: seams
---
# Seam registry — the debt inbox

Generated from note fields — do not edit between the markers
(`quaestor render`). Replaces: scattered recorded-seam prose.

<!-- generated:begin -->
| seam | status | surface | opened by | tracker |
|---|---|---|---|---|
| [[seam-220-netd-listener-poll]] | closed | sub-netd-server | chg-2026-06-18-net6b-poll-bridge | task #220 |
| [[seam-221-idle-pump-wake]] | closed | sub-kernel-ninep-dev9p-poll | fnd-net6b-r1-f3 | task #221 |
| [[seam-223-pump-tail-starvation]] | closed | sub-kernel-ninep-dev9p-poll | fnd-net6b-r2-f1 | task #223 |
| [[seam-240-lo-redial]] | closed | sub-netd-server | adt-net8d-r1 | task #240 |
| [[seam-80-pivot-orphan-mounts]] | closed | sub-kernel-territory | chg-2026-05-26-16c-attach-srv | task #80 |
| [[seam-848-pivot-walk-race]] | closed | sub-kernel-ninep-attach | fnd-16c-r1-f6 | task #848 |
| [[seam-90-death-half]] | closed | sub-kernel-ninep-client | fnd-8c3-r1-f1 | task #90 |
| [[seam-90-hung-server]] | closed | sub-kernel-ninep-client | chg-2026-07-19-90-death-block-through | v1.x |
| [[seam-9p-tag-block-on-full]] | closed | sub-kernel-ninep-session | adt-rw4-r1 | RW-4 R3-F3 register (scripture-vs-impl; user call) |
| [[seam-close-flush-unbounded]] | closed | sub-kernel-death | fnd-68-r2-f3 | unfiled |
| [[seam-co-fidless-wstat]] | closed | sub-kernel-ninep-dev9p | chg-2026-07-11-fid-lifecycle |  |
| [[seam-devcap-plain-caps-read]] | closed | sub-kernel-caps | chg-2026-08-02-authority-sweep | task #15 |
| [[seam-devdev-winsize-statless]] | closed | sub-kernel-devdev, sub-kernel-cons | chg-2026-08-02-console-sweep | task #19 |
| [[seam-dtb-blob-internally-trusted]] | closed | sub-kernel-dtb | chg-2026-08-02-boot-sweep |  |
| [[seam-el0-irq-tail-no-notes]] | closed | sub-kernel-exception | chg-2026-08-02-entry-sweep | task #21 |
| [[seam-exited-threads-wait-for-a-create]] | closed | sub-kernel-thread | chg-2026-10-20-in-proc-reap | OPEN-BUGS 2026-10-20 (the multi-threading overhaul, chunk C1) |
| [[seam-extinction-line-unserialized]] | closed | abi-boot-banner | chg-2026-08-16-cons-writer-set | unfiled -- yip to main 2026-08-16 |
| [[seam-fstat-errno-flattened-above-the-leaf]] | closed | sub-kernel-ninep-dev9p | chg-2026-08-16-dev9p-errno-class | unfiled -- yip to main 2026-08-16 |
| [[seam-kaslr-link-va-unchecked]] | closed | sub-kernel-kaslr, sub-kernel-boot-entry | chg-2026-08-02-boot-sweep | task #24 |
| [[seam-kobj-handle-release]] | closed | sub-stratum-bdev | chg-2026-08-02-stratum-sweep |  |
| [[seam-login-halcyond-fallback]] | closed | sub-stratum-session | fnd-kt1-r1-c12 | the KT-1 audit round 1 (C-F12); the d-1a deferral |
| [[seam-loom-sqpoll-owner-unbackstopped]] | closed | sub-kernel-loom | chg-2026-08-16-loom-charge-ledger | unfiled -- yip to main 2026-08-16 |
| [[seam-mm-directmap-cap-absolute]] | closed | sub-kernel-mm-phys | chg-2026-05-31-808-directmap-pagemap | #808 audit F2; Lazarus board bringup |
| [[seam-mount-graph-unmodeled]] | closed | sub-kernel-territory | fnd-stalk2-r1-f1 | unfiled |
| [[seam-netd-host-tests]] | closed | sub-netd-server, sub-netd-nic | adt-net2d-r1 |  |
| [[seam-poll-dedupe-direction-test]] | closed | sub-kernel-poll | fnd-pollwalk-r1-f2 | aux follow-up after the poll chunk |
| [[seam-poll-heap-waiters]] | closed | sub-kernel-poll | chg-2026-06-24-355-poll-decouple | #355 companion |
| [[seam-poll-hooks-per-list]] | closed | sub-kernel-poll | fnd-b0poll-r7-f1 | v1.x |
| [[seam-poll-srv-registry-retain]] | closed | sub-kernel-poll | chg-2026-06-10-rw2-poll-retain | RW-2 R2-poll F1 (#18) |
| [[seam-posix-pathname-form-gates]] | closed | sub-kernel-stalk | chg-2026-07-31-stalk-sweep | tasks #79-#87 (vivarium numbering) |
| [[seam-pouch-guard-pages]] | closed | sub-pouch-thread, sub-pouch-process | chg-2026-05-23-p6-threads-b | threads-9b F2 |
| [[seam-pouch-readyfd-aba]] | closed | sub-pouch-net | chg-2026-06-18-net6b4-close | #222 |
| [[seam-pouch-select-fd-bound]] | closed | sub-pouch-net | chg-2026-06-24-355-poll-decouple | #355 companion |
| [[seam-pouch-sigtstp-ignore]] | closed | sub-pouch-signal, sub-pouch-tty | chg-2026-07-18-pty3 | PTY-3 |
| [[seam-pouch-sock-single-user]] | closed | sub-pouch-net | chg-2026-05-23-p6-sockets | sockets-12 F4 |
| [[seam-pouch-spawn-envp]] | closed | sub-pouch-process | chg-2026-07-23-cl1b-process | CL-1b |
| [[seam-queue-note-fatal-after-post-wakes-nobody]] | closed | sub-kernel-notes | fnd-thread-c4-r2-f1 | OPEN-BUGS 2026-11-02T11:37Z; owned by item 11c |
| [[seam-scripture-invariant-mirror-drift]] | closed | inv-i32 | chg-2026-08-16-i32-scope-correction | unfiled -- yip to main 2026-08-16 |
| [[seam-srv-registry-lifecycle]] | closed | sub-kernel-devsrv | chg-2026-05-19-srv-birth |  |
| [[seam-timerwait-sharding]] | closed | sub-kernel-rendez | chg-2026-05-17-p5-tsleep | documented future optimization |
| [[seam-torpor-lock-wake-spin]] | closed | sub-kernel-torpor | chg-2026-05-23-torpor | torpor-8 audit F2 (P2, documented) |
| [[seam-torpor-reclaim-uaccess]] | closed | sub-kernel-torpor | chg-2026-07-04-torpor-lockfree | REVENANT R-5 F1 close; REVENANT section 9 |
| [[seam-union-mount-walk]] | closed | sub-kernel-territory, sub-kernel-stalk | chg-2026-05-13-p5-attach-mount | unfiled |
| [[seam-wb-close-flush-slot]] | closed | sub-kernel-ninep-dev9p | chg-2026-07-11-wb-staging |  |
| [[seam-242-selftest-nonfatal]] | open | sub-netd-nic | adt-net8d-r1 | task #242 |
| [[seam-350-async-eagain]] | open | sub-kernel-ninep-client | chg-2026-06-24-349-flow-control | task #350 |
| [[seam-372-latched-double-xcheck]] | open | sub-kernel-stalk | fnd-pounce-p5-f1 | task #372 |
| [[seam-56-netd-cancelled-tag]] | open | sub-kernel-ninep-client | fnd-5253-r1-f1 | task #56 |
| [[seam-66c-proc-fd]] | open | sub-kernel-path, sub-kernel-territory | fnd-66b-r1-f1 | task #66c |
| [[seam-70-tcg-watchpoint]] | open | sub-substrate-machine, sub-substrate-gates | chg-2026-08-01-substrate-sweep | #70 |
| [[seam-791-smp1-joey]] | open | sub-substrate-machine, sub-substrate-gates | chg-2026-08-01-substrate-sweep | #791 |
| [[seam-841-mi-harness]] | open | sub-kernel-ninep-client | chg-2026-06-03-841-pipeline | standing (carried across #841/#845/#349/#375/#52-#53/Loom/8c-3/#90) |
| [[seam-845-untrusted-server]] | open | sub-kernel-ninep-client | fnd-845-r1-f1 | v1.x (the n_uname trust-stamp seam family) |
| [[seam-87-disk-write-proof]] | open | sub-substrate-interactive, sub-substrate-gates | chg-2026-08-01-substrate-sweep | #87 |
| [[seam-932-devsrv-readdir]] | open | sub-kernel-devsrv | fnd-957-r1-f2 | task #932 |
| [[seam-9p-async-share-poll-reserve]] | open | sub-kernel-ninep-client | chg-2026-10-07-tag-pool | tag-pool audit r1 F6 (Fable 5.1) |
| [[seam-affinity-mask]] | open | sub-kernel-sched-smp | chg-2026-06-22-ti4-work-conservation | a future SYS_SCHED_SETATTR |
| [[seam-boot-banner-coupdate-list]] | open | sub-substrate-gates | chg-2026-08-16-boot-banner-mirror-set | yip to main 2026-08-16; sequel to main#244 |
| [[seam-buddy-bulk-op]] | open | sub-kernel-mm-phys | chg-2026-05-04-p1d-phys-allocator | HT11.R1-F6 |
| [[seam-console-chrome-on-handoff]] | open | sub-tapestryd | fnd-kt1-r1-c11 | the KT-1 audit round 1 (C-F11) |
| [[seam-cwg-parenthetical-refuted]] | open | sub-kernel-boot-sequence | chg-2026-08-16-boot-cwg-parenthetical | unfiled -- yip to main 2026-08-16 |
| [[seam-death-cascade-smp-harness]] | open | sub-kernel-death | chg-2026-06-01-811-death-interruptible | unfiled |
| [[seam-dirent-type-is-qid-type]] | open | sub-kernel-devproc | fnd-thread-c7-r1-f5 | OPEN-BUGS 2026-10-29T09:22:54Z |
| [[seam-eevdf-math]] | open | sub-kernel-sched | chg-2026-05-05-p2b-sched-dispatch | ARCH 2A-F6 -> RW-13 |
| [[seam-exiting-tails-never-sleep]] | open | sub-kernel-death | chg-2026-07-14-68-last-thread-out-close | unfiled |
| [[seam-expect-channel-close]] | open | sub-substrate-interactive | chg-2026-08-01-substrate-sweep | #78 residual |
| [[seam-f-notif-unwired]] | open | sub-kernel-weft, sub-kernel-loom | chg-2026-08-02-async-sweep |  |
| [[seam-fid-monotonic-reclaim]] | open | sub-kernel-ninep-client | fnd-stalk2-r1-f2 | RW-4 R3-F2 register |
| [[seam-gic-handler-slot-never-cleared]] | open | sub-kernel-gic, sub-kernel-irqfwd | chg-2026-08-02-devices-interrupt-time-sweep |  |
| [[seam-handle-based-dot]] | open | sub-kernel-territory | chg-2026-06-09-ls4-cwd | unfiled |
| [[seam-hmp-push]] | open | sub-kernel-sched-smp | chg-2026-06-05-864-hmp-foundation | ARCH 8.4.4 -- the verification boundary |
| [[seam-hwcap-boot-cpu-only]] | open | sub-kernel-boot-sequence, sub-kernel-alternatives | chg-2026-08-02-boot-sweep |  |
| [[seam-kstack-va-predictable]] | open | sub-kernel-thread | fnd-c10-r1-f7 | OPEN-BUGS 2026-11-03T13:06Z |
| [[seam-larder-cacheable-proxy]] | open | sub-kernel-larder, sub-kernel-ninep-dev9p | chg-2026-07-09-larder-l1e |  |
| [[seam-larder-lazy-array-robustness]] | open | sub-kernel-larder | fnd-25-r1-f1 |  |
| [[seam-larder-loom-bypass]] | open | sub-kernel-larder | fnd-l1f-r1-f2 |  |
| [[seam-larder-reused-dir-dentries]] | open | sub-kernel-larder | fnd-term2-r1-f1 |  |
| [[seam-larder-shrinker]] | open | sub-kernel-larder | fnd-29-r1-f1 |  |
| [[seam-larder-stale-child-attr]] | open | sub-kernel-larder | fnd-l1f-r1-f3 |  |
| [[seam-legate-member-sweep-race]] | open | sub-kernel-proc | chg-2026-08-01-proc-thread-sweep | unfiled |
| [[seam-loom-rearm-needs-blocking-enter]] | open | sub-kernel-loom | chg-2026-08-02-async-sweep |  |
| [[seam-loom-sqpoll-p3s]] | open | sub-kernel-loom, sub-kernel-poll | fnd-kt1-r1-a1 | memory bug_loom_poll_substrate_p3s.md; the KT-1 audit round 1 (A-F1..A-F4) |
| [[seam-native-exec-drops-sig-ign]] | open | sub-kernel-notes, sub-pouch-signal | chg-2026-11-03-item-11c | ARCH 8.8.3, item 11c |
| [[seam-nuname-trust-stamp]] | open | sub-kernel-syscall-dispatch, sub-kernel-ninep-attach | chg-2026-09-06-9p-identity-absorb | v1.x (the n_uname trust-stamp seam family) |
| [[seam-pouch-dirfd]] | open | sub-pouch-fs | chg-2026-07-23-cl1a-fs-wires | CL-1a |
| [[seam-pouch-dup2-target]] | open | sub-pouch-process | chg-2026-07-23-cl1b-process | CL-1b |
| [[seam-pouch-errno-channel]] | open | sub-pouch-seam, sub-pouch-fs, sub-pouch-net | chg-2026-05-22-p6-syscall-seam | POUCH-DESIGN.md 5.1 |
| [[seam-pouch-forkpty]] | open | sub-pouch-tty | chg-2026-07-18-pty3 | PTY-3 |
| [[seam-pouch-process-shared]] | open | sub-pouch-thread | chg-2026-05-23-p6-threads-b | POUCH-DESIGN.md 8.2 |
| [[seam-pouch-sendmsg]] | open | sub-pouch-net | chg-2026-06-18-net6a2-datacalls | #214 |
| [[seam-pouch-sigmask-per-thread]] | open | sub-pouch-signal | chg-2026-05-24-p6-signals-b | signals-13b F-SELF-1 |
| [[seam-proc-find-no-refcount]] | open | sub-kernel-proc | chg-2026-08-01-proc-thread-sweep | unfiled |
| [[seam-proc-name-torn-read]] | open | sub-kernel-devproc, sub-kernel-devctl, sub-kernel-proc | chg-2026-08-02-introspection-sweep | task #17 |
| [[seam-proxy-coord-eof]] | open | sub-stratum-session | chg-2026-08-02-stratum-sweep |  |
| [[seam-rfnameg-shared-territory]] | open | sub-kernel-territory | chg-2026-05-13-p5-attach-mount | unfiled |
| [[seam-rfork-flags-unimplemented]] | open | sub-kernel-proc | chg-2026-05-05-p2d-rfork-exits-wait | unfiled |
| [[seam-runq-rbtree]] | open | sub-kernel-sched | chg-2026-05-05-p2b-sched-dispatch | ARCH 8.4 design intent; Phase 7 |
| [[seam-sak-revoke-note]] | open | sub-kernel-proc | chg-2026-08-01-proc-thread-sweep | unfiled |
| [[seam-self-managing-handler-no-restart]] | open | sub-kernel-notes | fnd-thread-11c-r1-f4 | OPEN-BUGS, item 11c |
| [[seam-slub-debug-mode]] | open | sub-kernel-mm-slub | chg-2026-05-04-p1e-slub | named at P1-E; still unbuilt |
| [[seam-sparse-mpidr]] | open | sub-kernel-sched-smp | chg-2026-06-05-863-smp-soundness-core | the DTB MPIDR -> dense-logical-index map |
| [[seam-srv-9p-connect-unit]] | open | sub-kernel-devsrv | chg-2026-06-03-stalk3b-open-connect |  |
| [[seam-stratum-final-eviction-failure]] | open | sub-stratum-session | chg-2026-10-01-session-service-registries |  |
| [[seam-stratum-notify-peercred]] | open | sub-stratum-session, sub-stratum-server | chg-2026-08-02-stratum-sweep |  |
| [[seam-tapestry-battery-unowned]] | open | sub-tapestryd | chg-2026-09-02-h4b1-claim | H-4b-1 placement-claim doc pass, 2026-09-02 |
| [[seam-tickless-bare-metal]] | open | sub-kernel-sched-smp | chg-2026-06-22-ti4-work-conservation | owed at Lazarus / RPi |
| [[seam-torpor-cross-proc]] | open | sub-kernel-torpor | chg-2026-05-23-torpor | POUCH-DESIGN section 7, Tier-2 burrows |
| [[seam-viv-tier2-frame]] | open | sub-kernel-syscall-abi, sub-kernel-vivarium | chg-2026-09-22-arch81-scripture | ARCH 8.1 prerequisite |
| [[seam-warp-prove-unowned]] | open | sub-tapestryd | chg-2026-08-19-v3a-ring | V-3a coherent-ring doc pass, 2026-08-19 |
<!-- generated:end -->
