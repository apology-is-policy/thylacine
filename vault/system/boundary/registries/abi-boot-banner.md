---
id: abi-boot-banner
type: abi
kind: contract
stability: frozen
title: "The boot-banner contract — `Thylacine boot OK` and `EXTINCTION:`"
pinned-by:
  - "kernel/main.c (boot_mark_complete)"
  - "kernel/extinction.c"
  - "kernel/cons.c (cons_kernel_writer_begin/end -- the DELIVERY half)"
  - "docs/TOOLING.md §10"
mirrors:
  - "tools/board-boots.py (EXTINCTION: and the success line -- how a boot on a changed board ends)"
  - "tools/board-owner-boots.py (EXTINCTION: only -- an extinction is a fault in every start over a written card)"
  - "tools/interactive/ls-halcyon-modes.exp (EXTINCTION: only — modal status and focus witness)"
  - "tools/interactive/ls-halcyon-hidden-storage.exp"
  - "tools/interactive/tapestry-storage.exp (EXTINCTION: only -- an SDL program and the storage probe, and who pays for their pixels)"
  - "tools/interactive/ls-halcyon-storage-output.exp"
  - "tools/interactive/ls-halcyon-clipboard-pty-capacity.exp"
  - "tools/interactive/ls-halcyon-clipboard.exp"
  - "tools/interactive/ls-halcyon-clipboard-async.exp"
  - "tools/interactive/ls-nora-stopped-copy.exp"
  - "tools/interactive/ls-ut-paste.exp"
  - "tools/interactive/ls-session-account.exp"
  - "tools/interactive/ls-halcyon-paste-flow.exp"
  - "tools/interactive/ls-halcyon-transcript.exp"
  - "tools/interactive/ls-halcyon-seen.exp"
  - "tools/interactive/ls-halcyon-field.exp"
  - "tools/interactive/ls-halcyon-both-ways.exp"
  - "tools/interactive/ls-gfx-direct-pointer.exp"
  - "tools/interactive/ls-gfx-held-input.exp"
  - "tools/interactive/ls-halcyon-clipboard-restart.exp"
  - "tools/interactive/ls-halcyon-clipboard-uploads.exp"
  - "tools/interactive/ls-halcyon-paste-latency.exp"
  - "tools/interactive/ls-halcyon-pointer.exp"
  - "tools/interactive/ls-display-follow.exp (EXTINCTION: only)"
  - "tools/interactive/ls-display-follow-declared.exp (EXTINCTION: only)"
  - "tools/interactive/ls-display-follow-edid.exp (EXTINCTION: only)"
  - "tools/interactive/ls-display-stall.exp (EXTINCTION: only)"
  - "tools/interactive/ls-halcyon-session-media.exp"
  - "tools/interactive/ls-halcyon-session-short.exp (EXTINCTION: only)"
  - "tools/interactive/ls-graphical-sak.exp"
  - "tools/interactive/ls-graphical-sak-states.exp"
  - "tools/interactive/ls-graphical-sak-recover.exp"
  - "tools/interactive/ls-graphical-sak-poison.exp"
  - "tools/interactive/ls-graphical-sak-chain.exp"
  - "tools/interactive/ls-graphical-sak-backlog.exp"
  - "tools/interactive/ls-graphical-keys-overrun.exp"
  - "tools/interactive/ls-graphical-keys-behind.exp"
  - "tools/interactive/ls-graphical-sak-start.exp"
  - "tools/interactive/ls-graphical-sak-refused.exp"
  - "tools/interactive/ls-graphical-sak-unread.exp"
  - "tools/interactive/ls-graphical-sak-scale.exp (EXTINCTION: only)"
  - "tools/interactive/ls-graphical-sak-follow.exp (EXTINCTION: only)"
  - "tools/interactive/ls-graphical-sak-unmade.exp (EXTINCTION: only)"
  - "tools/interactive/ls-graphical-sak-pointer.exp (EXTINCTION: only)"
  - "tools/interactive/ls-halcyon-scale-session.exp (EXTINCTION: only)"
  - "tools/interactive/ls-halcyon-scale-fitted.exp (EXTINCTION: only)"
  - "tools/interactive/ls-halcyon-login-close.exp (EXTINCTION: only)"
  - "tools/interactive/ls-halcyon-login-keys.exp (EXTINCTION: only -- what is typed while the welcome is built)"
  - "tools/interactive/ls-halcyon-keymap.exp (EXTINCTION: only -- a guest with another keyboard layout)"
  - "tools/interactive/ls-gfx-console-close.exp (EXTINCTION: only)"
  - "tools/interactive/ls-gpu-dead.exp (EXTINCTION: only -- the dead-engine witness)"
  - "tools/interactive/ls-graphical-sak-dead.exp (EXTINCTION: only -- the dead-engine seat witness)"
  - "tools/interactive/ls-graphical-sak-chained.exp (EXTINCTION: only -- two takeover waits in series, ended by the bound from the chord)"
  - "tools/interactive/ls-graphical-sak-blank.exp (EXTINCTION: only -- a restore that gives the compositor's frame up, told to the compositor)"
  - "tools/interactive/card-lost.tcl (EXTINCTION: only -- what ls-gfx-card-lost, ls-gfx-console-card-lost and ls-graphical-sak-card-lost share)"
  - "tools/interactive/ls-gfx-card-lost.exp (EXTINCTION: only -- the normal session's strip for two lost disks)"
  - "tools/interactive/ls-graphical-sak-card-lost.exp (EXTINCTION: only -- the disks lost under a standing prompt)"
  - "tools/interactive/ls-gpu-sever.exp (EXTINCTION: only -- a latched gpu client ends the compositor's loop)"
  - "tools/interactive/ls-gpu-sever-boot.exp (EXTINCTION: only -- a compositor that dies under joey's boot check)"
  - "tools/interactive/ls-gpu-gap-late.exp (EXTINCTION: only -- a device that answers every command between two compositors late)"
  - "tools/interactive/ls-gpu-set-aside.exp (EXTINCTION: only -- an object the device will not free, and the next compositor)"
  - "tools/interactive/serve-rest.tcl (EXTINCTION: only -- what ls-graphical-rest and ls-graphical-keys-deaf share)"
  - "tools/interactive/ls-graphical-sak-client-death.exp (EXTINCTION: only -- a compositor that dies in a trusted episode)"
  - "tools/interactive/ls-graphical-sak-no-compositor.exp (EXTINCTION: only -- the secure attention key after the keeper gave up)"
  - "tools/interactive/ls-halcyon-session-restart.exp (EXTINCTION: only -- a session across a compositor restart)"
  - "tools/interactive/ls-halcyon-session-rebuild.exp (EXTINCTION: only -- a session's whole layout across a compositor restart)"
  - "tools/interactive/gpu-stall.tcl (EXTINCTION: only -- a display device that answers nothing for seconds)"
  - "tools/interactive/ls-halcyon-session-stall.exp (EXTINCTION: only -- the same in a graphical session)"
  - "tools/interactive/ut-errors.exp (EXTINCTION: only -- ut's line for a command that is not started)"
  - "tools/interactive/ls-columns.exp (EXTINCTION: only -- the frames of ls -l and ns, and an escape sequence in a name)"
  - "tools/interactive/ls-last-line.exp (EXTINCTION: only -- a command's last line without a line break)"
  - "tools/interactive/ls-halcyon-wheel.exp (EXTINCTION: only -- the wheel in a tile)"
  - "tools/interactive/ls-halcyon-menu-click.exp (EXTINCTION: only -- a click in an object's menu)"
  - "tools/interactive/ls-halcyon-tile-lost.exp (EXTINCTION: only -- a tile whose surface was taken)"
  - "tools/interactive/net-again.exp (EXTINCTION: only -- the network service is killed and comes back)"
  - "tools/interactive/net-again-boot.exp (EXTINCTION: only -- the same before the network is mounted)"
  - "tools/interactive/net-reset.exp (EXTINCTION: only -- nc and tcpproxy against a peer that answers and resets)"
  - "tools/interactive/net-refused.exp (EXTINCTION: only -- what a user may not set, and a fetch or a ping whose output nobody takes)"
  - "tools/interactive/ls-weft-flows.exp (EXTINCTION: only -- a flow's ring in a user's programs, over the guest's own loopback)"
  - "tools/interactive/ls-gfx-mode.exp (EXTINCTION: only -- a session's shell may not set the display's mode)"
  - "tools/interactive/ls-nora-kept.exp (EXTINCTION: only -- files the editor cannot read or save)"
  - "tools/interactive/nora-size.exp (EXTINCTION: only -- the terminal's answer to the editor's question for its size, and keys held down)"
  - "tools/interactive/nora-tile.exp (EXTINCTION: only -- the editor in a tile that is resized)"
  - "tools/interactive/tile-follow.exp (EXTINCTION: only -- prowl and quarry in a tile that is resized, and behind the shell)"
  - "tools/interactive/ls-halcyon-ballast.exp (EXTINCTION: only -- a graphical session whose memory account has a limit)"
  - "tools/interactive/ls-halcyon-relief.exp (EXTINCTION: only -- a graphical session whose memory account has a limit)"
  - "tools/interactive/ls-halcyon-footprint.exp (EXTINCTION: only -- what a session takes over a long run)"
  - "tools/interactive/ls-halcyon-under-pressure.exp (EXTINCTION: only -- a compositor's restart and the trusted path with little memory)"
  - "tools/interactive/under-limit.tcl (EXTINCTION: only -- what the two scenarios above share)"
  - "tools/interactive/sched-fair.exp (EXTINCTION: only -- a program that computes beside programs that wake each other)"
  - "tools/interactive/tag-tile.exp (EXTINCTION: only -- the program that a pane's tag names)"
  - "tools/interactive/ls-early-key.exp (EXTINCTION: only -- a key that is pressed before the console listens)"
  - "tools/interactive/ls-first-start.exp (EXTINCTION: only -- a system without an owner gets one, across power cuts)"
  - "tools/interactive/ls-login-page.exp (EXTINCTION: only -- what stands on the login's page after a refusal and a recovery)"
  - "tools/interactive/ls-renderer-gone.exp (EXTINCTION: only -- the console goes on at the serial line once its renderer has ended)"
  - "tools/interactive/ls-kept-disk.exp (EXTINCTION: only -- a disk that an earlier version left behind, under this system)"
  - "tools/interactive/ls-people.exp (EXTINCTION: only -- an image for people: a session, a logout and a second session)"
  - "tools/interactive/ls-system-disk.exp (EXTINCTION: only -- the system's files on a disk of their own, behind the host owner's)"
  - "tools/interactive/ls-system-disk-no.exp (joey exited non-zero -- a start with the wrong system disk)"
  - "tools/interactive/ls-power.exp (EXTINCTION: only -- the machine switching itself off, and a press during the start)"
  - "tools/interactive/ls-power-cut.exp (EXTINCTION: only -- what was written is there after a cut of the power)"
  - "tools/interactive/ls-power-session.exp (EXTINCTION: only -- the machine switching itself off under a graphical session)"
  - "tools/warp/warp-pair-restart.exp (EXTINCTION: only -- a display broker started after one that was ended)"
  - "tools/interactive/ls-mac-line.exp (EXTINCTION: only -- the line to the Mac, /srv/mac, against a fake app)"
  - "tools/interactive/ls-mac-folders.exp (EXTINCTION: only -- the shared folders through the guest's kernel, against the Mac app)"
  - "tools/interactive/ls-graphical-sak-soak.exp (EXTINCTION: only -- the seat's return, cycled)"
  - "tools/interactive/git-shell.exp"
  - "tools/interactive/ls-halcyon-session-dosbox.exp"
  - "tools/interactive/ls-halcyon-session-route.exp (EXTINCTION: only -- a session pane has no console place route)"
  - tools/interactive/pci-net-load.exp
  - "tools/interactive/im1-sak-lever.exp"
  - "tools/interactive/im3-lex-curiata.exp"
  - "tools/interactive/ls-bghome-stall.exp"
  - "tools/interactive/ls-imperium.exp"
  - "tools/interactive/viv-run.exp"
  - "tools/interactive/haul-post.exp"
  - "tools/interactive/haul-cape.exp"
  - "tools/interactive/haul-links.exp"
  - "tools/interactive/srv-connect-gate.exp"
  - "tools/test.sh"
  - "tools/smp-multiboot.sh"
  - "tools/test-cross-reboot.sh"
  - "tools/test-fault.sh (also the extinction MESSAGE bodies — see below)"
  - "tools/ci-idle-gate.sh"
  - "tools/np3-bench.sh"
  - "tools/verify-kaslr.sh (also `KASLR offset` — see below)"
  - "tools/warp/boot-probe.sh"
  - "tools/interactive/lib.exp"
  - "tools/interactive/dap-nora.exp"
  - "tools/interactive/nora-demo.exp (EXTINCTION: only — the gopls goodbye legs at each quit)"
  - "tools/interactive/rust-std-hello.exp (EXTINCTION: only — track R's std-on-device gate)"
  - "tools/interactive/lantern.exp (EXTINCTION: only — the deck presenter's gate)"
  - "tools/interactive/ls-3b.exp (EXTINCTION: only — the bare-touch capture)"
  - "tools/interactive/ls-halcyon-lantern.exp (EXTINCTION: only — the deck presenter in a Halcyon tile)"
  - "tools/interactive/ls-halcyon-lantern-haul.exp (EXTINCTION: only — the deck presenter on a Haul mount in a Halcyon tile)"
  - "tools/interactive/ls-halcyon-manual.exp (EXTINCTION: only — the Operator's Manual's Halcyon tasks on the default image)"
  - "tools/interactive/ls-jsc.exp (EXTINCTION: only — the JIT write thunk's out-of-bounds legs)"
  - "tools/interactive/ls-curl.exp (EXTINCTION: only — curl on the device's network)"
  - "tools/interactive/ls-webkit.exp (EXTINCTION: only — the browser engine paints a page)"
  - "tools/interactive/ls-halcyon-boosty.exp (EXTINCTION: only — the browser in a Halcyon tile)"
  - "tools/interactive/ls-libs.exp (EXTINCTION: only — the browser library tests' gate)"
  - "tools/interactive/ls-logout.exp (EXTINCTION: only — what a logout ends)"
  - "tools/interactive/ls-descriptors.exp (EXTINCTION: only — the native descriptor witnesses' gate)"
  - "tools/interactive/ls-fid-table.exp (EXTINCTION: only — the 9P fid table's ENFILE and recovery witness)"
  - "tools/interactive/flood-174.exp"
  - "tools/interactive/freeze-172.exp"
  - "tools/interactive/ls-gfx-font.exp"
  - "tools/interactive/ls-gfx.exp (EXTINCTION: only -- its bring-up wait for aurora's selftest line)"
  - "tools/warp/quarry-wedge.exp"
  - "tools/stall-watch.py (`kernel base:` — see below)"
  - "tools/check-arc-gates.sh"
  - "tools/display-modes/verify-console-mode.exp"
  - "tools/display-modes/verify-gpu-headless-1b.exp"
  - "tools/interactive/item10-ctrlc.exp"
  - "tools/interactive/ls-gfx-age.exp"
  - "tools/interactive/ls-gfx-inline-view.exp"
  - "tools/interactive/ls-gfx-gallery.exp"
  - "tools/interactive/ls-gfx-gl-virgl.exp (EXTINCTION: only)"
  - "tools/interactive/ls-gfx-jpeg.exp"
  - "tools/interactive/ls-gfx-restore.exp"
  - "tools/interactive/ls-gfx-session.exp"
  - "tools/interactive/ls-halcyon-instrument.exp"
  - "tools/interactive/ls-halcyon-session-instrument.exp"
  - "tools/interactive/ls-halcyon-session-boosty.exp (EXTINCTION: only -- the browser's window in a session tile)"
  - "tools/interactive/ls-gfx-session-image.exp"
  - "tools/interactive/ls-halcyon.exp"
  - "tools/interactive/pty-4.exp"
  - "tools/interactive/pty-susp-pouch.exp"
  - "tools/interactive/pty-susp-wait.exp"
  - "tools/interactive/r5f9-ash.exp"
  - "tools/test-smp-classify.sh (the classifier's own fixtures — both literals)"
  - "tools/testdata/smp-classify/real-pass-harness.log (a classifier input fixture)"
  - "tools/warp/composed-screen.exp"
  - "tools/warp/warp-poison-retire.exp (EXTINCTION: only)"
  - "tools/warp/warp-set-aside-late.exp (EXTINCTION: only -- a chain that ends after its compositor died)"
  - "tools/warp/warp-ring-late.exp (EXTINCTION: only -- a ring a program maps while its compositor dies)"
  - "tools/interactive/ls-gfx-dosbox.exp"
  - "tools/interactive/ls-gfx-dosbox-conf.exp"
  - "tools/interactive/ls-gfx-dosbox-duke3d.exp"
  - "tools/interactive/ls-gfx-dosbox-dynarec.exp"
  - "tools/interactive/ls-gfx-dosbox-input.exp"
  - "tools/interactive/ls-gfx-dosbox-tombraider.exp"
  - "tools/interactive/ls-gfx-throttle.exp"
  - "tools/interactive/ls-gfx-windows.exp"
  - "tools/interactive/im1-sak-lever.exp"
  - "tools/interactive/im3-lex-curiata.exp"
  - "tools/interactive/ls-serial-sak-typeahead.exp"
  - "tools/interactive/ls-imperium.exp"
  - "tools/interactive/ls-bghome-stall.exp"
  - "tools/interactive/s7-nora-probe.exp"
  - "tools/interactive/manual.exp"
  - "tools/interactive/pts-probe.exp"
  - "tools/interactive/ps-many.exp"
literals:
  - "Thylacine boot OK"
  - "EXTINCTION:"
  - "kernel base:"
literal-scan:
  - "tools"
literal-mentions:
  - "tools/test-board-owner-boots.py (a made-up machine says it to tools/board-owner-boots.py)"
  - "tools/warp-host.sh (a usage comment)"
  - "tools/interactive/go8d.exp (a prose note)"
  - "tools/check-console-lines.py (exempts the base line by its text; a reword only drops the exemption, and the check then fails)"
created: 2026-08-01
updated: 2026-12-31
---
## The surface

Exactly two strings on the UART are kernel ABI with the development tooling:

- **`Thylacine boot OK`** — boot success. Must appear on a line by itself.
- **`EXTINCTION:`** at start-of-line — catastrophic kernel failure (an
  Extinction Level Event; the thylacine's fate transposed onto a kernel that
  has lost the will to continue).

Everything else the banner prints — `arch:`, `cpus:`, `mem:`, `dtb:`,
`hardening:`, `features:` — is **informational** and free to evolve.

**`kernel base:` is not, and this note said it was.** Two tools parse it:
`tools/verify-kaslr.sh` greps `KASLR offset 0x[0-9a-fA-F]+` out of it, and
`tools/stall-watch.py`'s `KASLR_RE` compiles a regex over the whole line
including the parenthetical. Their failure modes differ in the way that
matters — the first
fails **loud** (an unparsed offset makes every boot's offset the empty string,
so the distinct-offset count collapses to 1 and misses the `>= floor(N*0.7)`
bar), the second fails **silent** (`if m:` with no `else`; `syms.slide` stays
`None`, so the watcher keeps running and simply stops symbolizing — losing
exactly the diagnostic it exists to give, at exactly the moment a guest has
stalled). And `verify-kaslr.sh` is the ROADMAP §4.2 exit-criterion gate for
[[inv-i16]], so a reformat of a line this note called free-to-evolve would
take an invariant's only runtime witness with it.

**The `EXTINCTION:` prefix is ABI; the message body after it is not — except
that one gate depends on thirteen of them.** `tools/test-fault.sh` runs twenty-three
variants (`ALL_VARIANTS`), and its `expected_for` case matches fourteen bodies:
`EXTINCTION: stack canary mismatch`, `... PTE violates W^X`, and since
2026-10-27 `... PTE violates W^X at install (kernel page)`, `... (kernel L2
block)`, `... (kernel L1 block)` and `... (user page)` (the
four `wxe_install_*` variants, printed by `arch/arm64/mmu.c`'s leaf encoders;
operator vote 22; `extinction_mmu_off`, since 2026-10-27, expects the `(kernel
page)` body too, printed before the MMU is on), `... BTI fault`,
`... kernel stack overflow` (eight provokers; where the path is the claim, `require_for` also names `(thread stack, caught at the vector)`, `(overflow-stack guard)` or `(current-thread kstack guard)`, so those three parentheticals are tool-matched too), `... recursive kernel fault`,
`... el1-sync recursion` (printed by `arch/arm64/exception.c`'s recursion
guard, not by `extinction()`), and, since 2026-10-14, `EXTINCTION: peer chatter:
this banner must reach the wire whole` (`extinction_peer_chatter`, which
`whole_line_for` matches as an entire line, so a banner torn by a peer's
console byte fails it), and, since 2026-10-26, `EXTINCTION: CSPRNG unseeded:
no source gave the boot reseed entropy;
refusing to start userspace` (`no_entropy`, printed by `kernel/main.c`'s vote-18 refusal
on a launch with no strong entropy source), and, since 2026-10-27, `EXTINCTION:
unhandled kernel alignment fault` (`vbar_pre_reloc` and `vbar_pre_mmu`, printed by
`arch/arm64/fault.c`'s alignment arm for a fault taken with the MMU off;
`vbar_boot_main` expects the `PTE violates W^X` body), and, since 2026-12-28,
`EXTINCTION: the device tree's seeds could not be wiped; refusing to start
userspace` (`seeds_left`, printed by `kernel/main.c`). The comment directly above it says "Keep the
case below in sync with this" — an instruction to a person, inside the file,
which is the weakest form of the guarantee ([[dec-2026-08-15-cutover]]).
Reword one of those messages for clarity and the corresponding
fault-injection variant reports the protection did not fire. This paragraph's
rule is the project's since the operator's vote of 2026-09-25
([[dec-2026-09-25-extinction-bodies]]): `CLAUDE.md` and
`docs/agent/BOOT-BANNER.md` had made every `EXTINCTION:` string ABI
([[fnd-b1d-r3-s2]] is where the two readings met), and now state this one. A
body that gains a consumer joins the set above, and rewording it is then a
format break.

## Why it is frozen

It is the whole agentic loop's success signal, and the mirror set above is
what that means concretely. The authoritative `mirrors` list below tracks the
combined main and aux harnesses. The DERIVED check verifies the set;
`stall-watch.py` matches `kernel base:` and `real-pass-harness.log` is a
captured-log fixture rather than a program.

**Reading the counts below.** The dated measurements further down (the 2026-08-18
main#245 census, the delivery classification, the "resync grew to twenty-eight"
and "s7-nora-probe" subsections) describe the set **as it stood at each of those
points** — fifteen, then twenty-eight, then twenty-nine — and are kept as the
historical record, not re-tallied at every merge. The current authoritative
total is the **forty-one mirrors + two mentions = forty-three** above (the
forty-first, 2026-09-16, is `manual.exp`, whose exit-status proc carries its
own `EXTINCTION:` arm); the DERIVED
check (not a hand count) is what holds it correct.

### The resync grew the set to twenty-eight (2026-09)

The 2026-09 vault resync added thirteen consumer gates to `mirrors` — the
`.exp`/`.sh` gates that `expect` or watch a literal and break if it changes,
which had accumulated on `main` while the vault branch was behind. All thirteen
match a literal (verified by grep); by which:

- **`Thylacine boot OK`** (5): `check-arc-gates.sh`, `verify-console-mode.exp`,
  `verify-gpu-headless-1b.exp`, `test-smp-classify.sh`, `real-pass-harness.log`.
- **`EXTINCTION:`** (11): `verify-gpu-headless-1b.exp`, `item10-ctrlc.exp`,
  `ls-gfx-age.exp`, `ls-gfx-restore.exp`, `ls-gfx-session.exp`, `ls-halcyon.exp`,
  `ls-halcyon-instrument.exp`, `pty-susp-pouch.exp`, `r5f9-ash.exp`,
  `test-smp-classify.sh`, `composed-screen.exp`.
- **`kernel base:`** — none; `stall-watch.py` remains the sole matcher.

By the four-class taxonomy above (program / document / inert / phantom), eleven
are **programs that deliver**: the ten interactive/display/warp `.exp` gates
boot a real guest through `lib.exp`, so a reworded literal fails to match real
boot output and is caught, and `check-arc-gates.sh` reads real boot output for
its verdict. **Two do not deliver**: `test-smp-classify.sh` is the classifier's
own unit test — explicitly "no boots", over fixtures — and
`real-pass-harness.log` is one of those fixtures (data). For those two the
literal is self-consistent within a crafted input; unlike the 2026-08-18
`test-fault.sh`/`verify-kaslr.sh` finding, these two are no-delivery **by
design** (a classifier unit test must not boot), so their obligation is
co-update only, never detection.

This grew the delivery table's `Thylacine boot OK` matchers 8 -> 13 and
`EXTINCTION:` 14 -> 24. The growth is recorded by
[[chg-2026-09-05-boot-banner-mirror-recount]], which carries `mirrors-checked`
for all twenty-eight — the R6 grandfather fix ([[chg-2026-09-05-r6-grandfather]])
is what lets a mirror-growing chg carry the full current set cleanly.

### s7-nora-probe: one EXTINCTION deliverer added (2026-09-07)

The s7 F3 chunk's interactive gate `tools/interactive/s7-nora-probe.exp` was
added to `mirrors` — an `expect` gate that boots a real guest through `lib.exp`
and fails on `EXTINCTION:` in each of five session phases (before login, during
session spawn, before the root tile, launching nora, while nora is held). It
matches `EXTINCTION:` only (0 `Thylacine boot OK`, 0 `kernel base:`), so it is a
**program that delivers**: a reworded extinction prefix fails to match real boot
output and is caught. This brings the set to twenty-nine and the delivery
table's `EXTINCTION:` matchers 24 -> 25 (boot-OK and kernel-base unchanged). It
is a post-resync add, not one of that subsection's thirteen. Recorded by
[[chg-2026-09-07-boot-banner-s7-nora-probe]], which carries `mirrors-checked`
for the full twenty-nine under the same R6 grandfather rule.

### The two HALCYON-INSTRUMENT gates: two EXTINCTION deliverers added (2026-09-14)

The HALCYON-INSTRUMENT I-2 chunk added `tools/interactive/ls-halcyon-
instrument.exp` to `mirrors` (the console-lever + profile image) without
bumping the counts here, and the I-4 chunk added
`tools/interactive/ls-halcyon-session-instrument.exp` (the session + profile
image) — both `expect` gates that boot a real guest through `lib.exp` and fail
on `EXTINCTION:` in each of their phases (before login, during the session
spawn, before the root tile and the rails, through the footer's conditions,
the rail's buttons, the retained tile and its restart, the logout). Each
matches `EXTINCTION:` only (0 `Thylacine boot OK`, 0 `kernel base:`), so each
is a **program that delivers**: a reworded extinction prefix fails to match
real boot output and is caught. Together they bring the set to thirty-one and
the delivery table's `EXTINCTION:` matchers 25 -> 27 (boot-OK and kernel-base
unchanged).

### The co-update list has never described that population

`TOOLING.md §10` and `CLAUDE.md` state a **four-file lockstep**. Until
2026-08-15 it read `tools/run-vm.sh`, `tools/agent-protocol.md`, `CLAUDE.md`,
`TOOLING.md`. Every member is worth stating plainly:

- **`tools/agent-protocol.md` never existed.** Planned in Phase 1, never
  written, named as a mandatory co-update target for the project's life.
  Retired 2026-08-15 on the user's vote (main#244) in favour of pointing at
  `TOOLING.md §10`, which *is* the agent-side protocol. **This note carried the
  phantom too**, in this section, until the sweep below.
- **`tools/run-vm.sh` consumes neither string** — zero matches; it is a 496-line
  QEMU *launcher* that builds a command line and hands over an interactive
  UART. It never reads boot output. It is still the first member of the
  corrected list. A reader who changes the banner and dutifully opens it finds
  nothing to change, which is the same lesson main#244 drew about the phantom:
  an unfollowable member teaches the reader the list is advisory, and the
  members beside it are real.
- **`CLAUDE.md` and `TOOLING.md` are documents, not matchers.** They go stale;
  nothing breaks. Putting them in one undifferentiated list with programs is
  why the phantom and the inert member could both sit there unremarked: the
  list has no property that any member is checked against, because its members
  do not share one.

So the corrected four-file list still names one file that cannot break and
misses twenty-eight that can (the boot-OK/EXTINCTION matchers; fourteen when
this was written, twenty-seven at the resync, twenty-eight since s7-nora-probe).
That is
[[seam-boot-banner-coupdate-list]].

### A fourth class the taxonomy above does not have: the mirror nothing runs

The three failure classes enumerated above are *phantom* (named, never
existed), *inert* (exists, matches nothing), and *document* (matches, but only
goes stale). The implied fourth is the healthy one — the **program**, which
"breaks silently and immediately".

Measured 2026-08-18 (main#245): **two of the fifteen mirrors were programs that
nothing invoked.** `tools/test-fault.sh` and `tools/verify-kaslr.sh` had no
Makefile target, no gate, no CI step, and no caller anywhere in `tools/` — the
only references to either were two *comments* in sibling scripts. Established
by a census over `Makefile` + `tools/` + `.github` with a control at each end
(`ci-smp-gate.sh` resolved to a target; `test-fault.sh` resolved to prose).

So they hold a program's **update obligation** — reword a literal and they must
be co-updated, exactly as `mirrors` says — while having **no failure behaviour
at all**. They do not break loudly, and unlike a document they do not even
become visibly wrong to a reader: nothing executes them, so the mismatch is
never evaluated. That is strictly worse than the document class, which at least
misleads someone who reads it.

**Why this matters to THIS note specifically.** The mirror rule is sound and
unaffected: it answers "who must be co-updated", and an unrun program must
still be co-updated. But it is easy to read a fifteen-member derived mirror set
as *defence in depth* — fifteen consumers that would catch a botched reword.
For two of those fifteen that was false, and would have stayed false
indefinitely. **A mirror set bounds the co-update obligation; it does not
bound the detection latency, and only the members something actually runs
contribute to detection at all.**

This is the same shape as [[seam-extinction-line-unserialized]] one level up: a
contract on a *value* is silent about its *delivery*, and here a contract on the
*set of readers* is silent about whether any of them ever *reads*.

Closed for these two on 2026-08-18 by main `55c5d2f8`, which gave each a
Makefile target and — the load-bearing half — an entry in `CLAUDE.md`'s
"Build + test commands" block. Both were *already* named in `CLAUDE.md`, twice
each, the same count as `test-a72` and `check-v80-floor`, which did not rot; the
difference was that the orphans appeared only in this surface's own prose,
listed as things that would BREAK, never as commands to run. Presence in the
auto-loaded file is not the anti-rot property; presence in its **command block**
is.

### The mirror set is now DERIVED, not declared

The program half of this is mechanically checkable and the document half is
not, so that is exactly where the line was drawn. `literals` /
`literal-scan` / `literal-mentions` in this note's frontmatter are the
declaration; quaestor sweeps the scan roots and diffs the hit set against
`mirrors` ∪ `pinned-by` ∪ `literal-mentions`. **It fails, it does not warn.**

Two directions, because they catch different failures:

- **undeclared** — a file matches a literal and this note does not name it.
  The new-consumer case: someone writes another `.exp` and it silently joins
  the ABI's blast radius. This would have fired the day `dap-nora.exp` was
  written.
- **unmatched** — this note names a file containing none of the literals. The
  rename-or-retire case, and the one that turns a mirror list into fiction an
  entry at a time. It is how `tools/agent-protocol.md` survived: nothing ever
  asked whether the named file matched anything.

Plus a **positive control**: an empty hit set is a FAIL, never a pass. A
declared ABI whose literals appear nowhere means the scan is broken or the
literals are wrong. That control is not decoration — the first implementation
borrowed a tree-walker whose filter admits only C-family kernel sources, so
scanning `tools` returned no files and the check reported all fifteen mirrors
as unmatched: fifteen confident findings measured against no data.

**It also runs inside `quaestor owner`**, which is the half that matters, and
the condition main set when voting for this shape: a lint that only runs under
`vault lint` is safe-if-remembered wearing a check's clothing. The instance
rewording a banner string is on another track and never runs the vault's lint
suite — but it does run `owner` at the mandatory doc-update step, on the very
paths it is changing. A file matching a literal and absent from `mirrors` is
named to the person creating it.

**What it cannot judge is comment-versus-code.** `tools/warp-host.sh` names the
banner in a usage comment and `tools/interactive/go8d.exp` in a prose note;
both go stale rather than break, so neither is a mirror. That call is made once
per file and recorded in `literal-mentions`. If a file listed there later grows
a genuine matcher, the check stays quiet — from the outside the two look
identical. What it does guarantee is that **no file joins the hit set
unnoticed**: the mention list is a set of decisions somebody made, not a set of
files somebody skipped.

**And it cannot cover the document half at all**, by construction. `docs/` is
full of prose quoting these strings, so a scan there would drown. That is not a
gap being hidden — it is the diagnosis above, honoured: the co-update list
conflates programs (which break) with documents (which merely go wrong), and
only the first kind is derivable. The other half is closed differently:
`TOOLING.md` and `CLAUDE.md` now **repoint at this note's `mirrors`** instead of
carrying a competing transcription. Neither half would have sufficed alone.

## The emission rule, and what changed at A-5a

The banner is **not** printed by `boot_main` at the end of bring-up, and it
is no longer tied to init's exit. joey signals `SYS_BOOT_COMPLETE` after its
boot-test asserts pass and just before it becomes the persistent session
supervisor (it getty-loops `/sbin/login`), and `boot_mark_complete()` prints
the line. joey is long-running init and does not exit on success, so there
is no exit to ride.

Three properties the emission must keep:

1. It appears **only after** init's boot-test asserts have passed — a
   pre-completion failure exits joey non-zero, which extincts in `joey_run`,
   so the banner never prints.
2. It does not appear if the kernel extincted, or if init failed, before
   signalling.
3. `SYS_BOOT_COMPLETE` is **one-shot and gated on the caller being
   console-attached** (joey, the boot console-trust anchor) — so a spawned
   child cannot emit a premature banner and manufacture a false PASS.

## The delivery hazard: an unchanged string that does not arrive

Everything above is about the string's **value**. None of it covers the string
**arriving intact**, and that is a separate ABI surface which was open for the
project's life.

The banner was emitted through the lock-free byte-at-a-time UART path, holding
none of the console's writer role. The compositor writes the console *through*
that role. A role serializes only against writers who take it — so on a boot
where both wrote at once the result was

    Thylacine tboapot esOKtr
    yd: scanout pending-direct 0 (1280x800)

the banner woven byte-wise through the compositor's line. **The string was
byte-correct, emitted by the right code, at the right moment, and did not
match.** The consumer timed out reporting no boot marker on a provably healthy
guest — login reached, both users authenticated, zero extinctions.

**"Must appear on a line by itself" reads as a property of the emitter and is
not one.** It is a joint property of the emitter and of every concurrent writer
of the same device, which means it cannot be established by inspecting the code
that prints it. This note stated the requirement in its first paragraph and
carried no obligation that would produce it.

Closed by enrolling the kernel's own emitters in the console writer role
([[sub-kernel-cons]]). Two properties of that fix belong here because they bound
what the guarantee is worth:

- **It excludes the extinction path deliberately.** Those emitters run on a
  dying machine and must stay lock-free and bounded, so `EXTINCTION:` has the
  *old* delivery guarantee — none. That is the right trade (a torn crash line
  still contains the anchored prefix far more often than a parked crash
  handler prints anything at all), but it means the two ABI strings do not have
  the same integrity.
- **It prefers a torn line to a dropped one.** If the park is interrupted by a
  death unwind, the emitter proceeds *unserialized* rather than losing the
  line.

### The protected string has the narrower readership

Forced to enumerate by the mirror rule, and the answer inverts the fix's value.
Classifying all thirty-one mirrors by which literal each actually matches
(a mirror matching two literals is counted in both rows):

| Literal | Delivery | Mirrors matching |
|---|---|---|
| `Thylacine boot OK` | **serialized** (writer role) | 13 |
| `EXTINCTION:` | **unserialized** — lock-free, no role | **27** |
| `kernel base:` | unserialized | 1 |

**Almost every consumer of this ABI matches an unserialized string** — 27 of
the 31 match `EXTINCTION:` and one matches `kernel base:`, both emitted without
the writer role — while the one string that got a delivery guarantee, the
banner, is matched by under half of them. The crash path emits through the same lock-free byte-at-a-time put the
banner used, does **not** stop peer processors first, and its pre-emit flush is
a bounded try-lock that *skips* when a peer holds the ring — so a peer mid-write
is precisely the case it declines to handle.

Two costs, and they differ in kind:

- **A torn prefix loses a corruption verdict.** Consumers check `^EXTINCTION:`
  first on every poll, and the multi-boot classifier keys its corruption class
  on it. A tear demotes a real corruption to the unclassified bucket — the
  classifier's own worst outcome, arrived at from outside it.
- **A torn message body inverts a fault-injection result.** The fault gate
  matches seven full message strings (seventeen matches in that file alone); a
  torn one reports that a protection **did not fire** when it fired correctly.

Recorded as [[seam-extinction-line-unserialized]] rather than fixed here. The
exclusion is deliberate and the reasoning behind it is sound — a primitive that
parks must never run on a dying machine — so the lift is a *try*-acquire of the
role rather than a park, which is the shape the pre-emit flush already uses.
That is the implementation track's call.

## Consumer obligations

- **Extinction outranks the banner.** A crash is a FAIL whether or not the
  banner also printed. Every consumer checks `^EXTINCTION:` first on every
  poll.
- **The banner is not the end of the boot.** Because joey persists, a getty
  or login fault can crash *after* a green banner. Consumers watch a grace
  window (`BANNER_GRACE`, default 3 s) before declaring PASS.
- **Match with `grep -a`.** Boot logs carry binary spill; without it grep
  declares the file binary and reports "binary file matches" — which a `-q`
  test reads as a match and a negated test reads as its opposite.
- **Anchor `EXTINCTION:` at start-of-line** (`^`). It appears mid-line in
  quoted context (log slices, this note) and an unanchored match reports a
  crash that did not happen.

## Prosecution

- Any change to either string is an ABI break requiring the **full `mirrors`
  set** to move in the same commit — not the four-file list the scripture
  states, which names one file that cannot break and omits the twenty-eight
  boot-OK/EXTINCTION matchers that can.
- A change to the `kernel base:` line is an ABI break too, notwithstanding
  that this note called it informational for two weeks. `verify-kaslr.sh` is
  I-16's runtime witness.
- A reworded extinction **message** is an ABI break for `test-fault.sh`'s
  twenty-three matched variants (thirteen bodies), which is not what "the prefix is the
  ABI" leads a reader to expect.
- **Settled 2026-09-25** (the item the 2026-09 recount left open): the
  `el1_sync_runaway` body is already in the pinned set. `test-fault.sh` lists
  the variant in `ALL_VARIANTS` and expects `EXTINCTION: el1-sync recursion`
  in `expected_for`, and a live run passed it: `tools/test-fault.sh` on
  b1d-loader 44ef3a5d, 2026-09-25, 8 PASS and 0 FAIL, the `el1_sync_runaway`
  line reading "saw 'EXTINCTION: el1-sync recursion'; 'console-ring: NOT held'
  absent". The variant joined the gate on 2026-08-18 (5de6093f), two days
  after this note counted seven; the 2026-09-05 recount kept the count and
  left the question open.
- Any new path that can print `Thylacine boot OK` outside
  `boot_mark_complete` breaks the one-shot console-attached gate, which is
  the only thing preventing a forged PASS.
- A consumer that matches the banner without an extinction pre-check, or
  without the grace window, will report a crashed boot as green.
- **A new kernel emitter of either literal must take the console writer role.**
  This is a delivery obligation, not a content one, and it does not appear
  anywhere in the co-update list or the derived mirror check — both of which
  reason entirely about *who reads the string*. Nothing here can detect an
  emitter that prints the right bytes unserialized; the failure surfaces only
  as a consumer timeout on a healthy guest.
- **Do not "fix" a tear by flushing before the emit.** A flush drains what is
  already queued and does nothing about a peer that starts writing during the
  emit. That half-fix was in place, with a comment naming this exact tear, and
  did not prevent it.

## Referenced by

[[sub-substrate-gates]] · [[sub-substrate-machine]] ·
[[sub-substrate-interactive]] · [[moc-substrate]] · [[sub-kernel-cons]] (the
delivery half).

### Native clipboard qualification consumer (October 3)

The opt-in `ls-halcyon-clipboard` scenario fails on `EXTINCTION:` during boot
and session work. It is a new mirror of the unchanged prefix, not a new banner
or message-body contract. Its native byte/SAK workflow is recorded in the
Halcyon interaction status and substrate interactive dossier.

### Private-ring clipboard consumer (November 3)

The opt-in `ls-halcyon-clipboard-async` scenario fails on `EXTINCTION:` during boot
and at each of its probe runs. It is a new mirror of the unchanged prefix.

### Stopped-server consumer (November 3)

The opt-in `ls-nora-stopped-copy` scenario fails on `EXTINCTION:` during its probe's
run. It is a new mirror of the unchanged prefix.

### Paste-flow consumer (November 4)

The opt-in `ls-halcyon-paste-flow` scenario fails on `EXTINCTION:` at every step of its
session. It is a new mirror of the unchanged prefix.

### Transcript consumer (December 24)

The opt-in `ls-halcyon-transcript` scenario fails on `EXTINCTION:` at every wait of its
session. It is a new mirror of the unchanged prefix.

### Clipboard restart, uploads and pictures consumers (December 29)

The opt-in `ls-halcyon-clipboard-restart`, `ls-halcyon-clipboard-uploads`, `ls-halcyon-seen`,
`ls-halcyon-field` and `ls-halcyon-both-ways` scenarios fail on `EXTINCTION:` at every wait of
their sessions. They are new mirrors of the unchanged prefix.

### Pointer over a direct scanout, held keys (December 29 and 30)

The `ls-gfx-direct-pointer` scenario fails on `EXTINCTION:` at every wait of its session, and
`ls-gfx-held-input` at the wait of its own for the console's counters. They are new mirrors of
the unchanged prefix.

### Paste-latency consumer (November 17)

The opt-in `ls-halcyon-paste-latency` scenario fails on `EXTINCTION:` at every wait of its
session. It is a new mirror of the unchanged prefix.

### Paste-key consumer (November 3)

The opt-in `ls-ut-paste` scenario fails on `EXTINCTION:` during its probe's run. It is a
new mirror of the unchanged prefix.

### Login-page consumer (December 30)

The `ls-login-page` scenario fails on `EXTINCTION:` at every wait from the boot to the
session. It is a new mirror of the unchanged prefix.

### People consumer (December 30)

The `ls-people` scenario fails on `EXTINCTION:` before the first login and at the logout
between its two sessions. It is a new mirror of the unchanged prefix.

### Login-keys consumer (December 29)

The `ls-halcyon-login-keys` scenario fails on `EXTINCTION:` at every wait of its
session. It is a new mirror of the unchanged prefix.

### Keyboard-layout consumer (December 30)

The `ls-halcyon-keymap` scenario fails on `EXTINCTION:` at every wait of its session. It
is a new mirror of the unchanged prefix.

### Session-account consumer (November 4)

The `ls-session-account` scenario fails on `EXTINCTION:` while it reads an account. It
is a new mirror of the unchanged prefix.

### Existing PTY-envelope consumer (October 4)

The opt-in `ls-halcyon-clipboard-pty-capacity` scenario also fails on
`EXTINCTION:` during boot/session setup. Its executable matcher is an ABI mirror,
not merely a literal mention. The runner keeps the failed larger-workspace
witness separate from this sixteen-PTY/fourteen-controller qualification.
