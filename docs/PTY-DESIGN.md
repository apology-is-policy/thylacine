# PTY-DESIGN.md — pseudoterminals, process groups, and job control (I-20)

**Binding design — SIGNED OFF 2026-07-17** (the Fable design pass; four user
votes P1–P4 below). This is the canonical scripture for the Phase-8 PTY
master/slave surface that ARCH §23.5 sketched and LS-8 deferred. It concretizes
**I-20** (master/slave atomicity, reserved-and-unwritten until now) and lands
the kernel process-group / session / controlling-terminal apparatus job control
needs. Grounded in a full as-built substrate survey (2026-07-17) — every "exists
/ does not exist" claim is verified against the tree, not assumed.

Cross-refs: ARCH §23.5 + §23.5.1 (the LS-8 line discipline this reuses) + §28
I-20; LIFE-SUPPORT.md LS-8 (the deferred list this closes); UTOPIA-SHELL-DESIGN
§10 (the job-control consumer requirements); `specs/pty.tla` (the model, landed
with this pass); `docs/reference/111-cons.md` (the ldisc being de-globalized).

---

## 1. The four votes (P1–P4, user 2026-07-17)

- **P1 — the PTY is a USERSPACE 9P server.** `ptyfs` (a native `libthyla-rs`
  Proc) serves `/dev/ptmx` + `/dev/pts/<n>` over 9P, modeled on netd's `/net`
  clone idiom (the only working dynamic-instance-mint precedent — and it is
  userspace). This is the unanimous grain: Plan 9 (a rio window IS a pty,
  serving `/dev/cons` over a pipe), Fuchsia `ptysvc`, Genode `terminal`, Hurd
  `term` — all userspace; ARCH §23.5 already said "a 9P server." The I-27
  trusted-path argument that forced the *console* cooking into the kernel does
  NOT apply — a PTY slave hosts tmux/vim/ssh, never the login prompt (that stays
  `/dev/cons`, kernel).
- **P2 — full POSIX sessions + process groups.** `sid` + `pgid` on `struct
  Proc`; `setsid`/`setpgid`/`getpgid`/`getsid`. Sessions (not just groups) carry
  controlling-terminal acquisition, `SIGHUP`-on-leader-death, and orphaned-pgrp
  handling — the parts a foreground-only model silently omits, and what Pouch
  bash/tmux/ssh need 1:1.
- **P3 — Ctrl-Z generalizes the existing debug stopped-state.** The Go-debugger
  arc built an audited fully-stopped thread-state (`debug_rendez` + stop/resume
  under `g_proc_table_lock`, `specs/debug_stop.tla`, I-39). Job-control stop gets
  a second, non-`CAP_DEBUG` entry (SIGTSTP self-stops the foreground group,
  SIGCONT resumes) rather than a duplicate mechanism — audit-bearing: it must not
  weaken I-39.
- **P4 — spec-first RE-ENABLED for I-20** (`specs/pty.tla`, the 7th instance of
  re-enable point (a), after Tapestry's T-1): the master/slave atomicity is
  literally the concurrency class the discipline exists for; the model lands
  before the impl.

---

## 2. The as-built ground truth (survey 2026-07-17)

Reusable (LS-8 + the tree already have it):
- The **line-discipline cooking** — the five-flag truth table
  (`ICANON/ECHO/ISIG/ICRNL/ONLCR`) + the cooked line buffer + echo/erase +
  `ONLCR` (`kernel/cons.c::cons_rx_input`), complete + unit-tested. **But
  `g_cons`-WELDED** (a single file-scope `static struct cons_input`); PTY must
  de-globalize it into an instantiable **ldisc** unit.
- The **consctl parse/render grammar** (`cons_set_mode_cmd`/`cons_render_mode`) —
  the `+name`/`-name` atomic-multi-flag surface, the intended `tcsetattr`↔string
  seam; reusable per-pts.
- The **poll mechanism** — per-object `poll_waiter_list` + register-then-observe
  (`poll.h`); cleanly backs two independent pollable endpoints (master + slave).
  A RAM-backed PTY runs in **process context**, so it does NOT inherit the cons
  IRQ→`console_mgr` deferred-wake relay (`cons_poll.tla`'s complexity is
  cons-only).
- The **interrupt-note path** (`ISIG`→`interrupt`) — the Ctrl-C delivery
  primitive, retargeted from the single `g_console_owner` to a foreground pgrp.
- The **dynamic-instance qid-encoding** — netd's clone idiom
  (`CONN_FLAG|proto|N|filekind`; the kernel 9P client accepts the clone-rebind
  `Rlopen` qid) is the `/dev/ptmx`→pts blueprint.

New machinery (does not exist):
- **No process groups / sessions / controlling terminal.** `struct Proc` has no
  `pgid`/`sid`; the Ctrl-C target is a single global `g_console_owner` Proc.
- **No job-control stopped thread-state** (only the I-39 debugger stop).
- **No per-fd termios** (one global `termios` word on `g_cons`).
- **No `winch`/`susp`/`cont`/`quit`/`hup` notes** (the set is closed to
  `interrupt`/`kill`/`pipe`/`child_exit`/`snare:*`).
- **No kernel Dev that mints dynamic per-open instances by qid** (the precedent
  is userspace-only — which P1 embraces).

First real consumer: NONE in-tree today (Aurora is cons-level per AURORA §10;
Utopia uses `/dev/cons` directly). The first consumer is a future terminal
multiplexer or the sshd server side (both Pouch, both later). So PTY is built to
the POSIX shape those need, proven by a **synthetic `openpty` round-trip E2E**
(the netd-loopback analog), not gated on a live multiplexer.

---

## 3. Architecture — the kernel/userspace seam (the crux)

The split follows the trust boundary: **the security-sensitive signal routing is
kernel; the byte/cooking engine is the userspace server.**

```
   Terminal emulator / tmux / sshd  (master fd)
        |  9P read/write over /dev/ptmx-minted master
        v
   ptyfs (userspace 9P server, native libthyla-rs) ── owns ──►
        the M2S + S2M rings, the per-pts LDISC (cooking + per-pts termios),
        the per-pts winsize, the qid-encoded /dev/pts/<n> presentation
        |  its ONLY signal ask: SYS_TTY_SIGNAL(pts_fd, class)
        |  -- "a signal-class event (INT/QUIT/TSTP/WINCH) occurred on MY pts N"
        v
   KERNEL ── owns ──► the session/pgrp state (sid, pgid on Proc),
        the controlling-terminal binding (pts N ↔ session S ↔ fg_pgid),
        the note-to-PGRP delivery, the generalized stopped-state (Ctrl-Z)
        v
   The child under its controlling terminal  (slave fd = /dev/pts/<n>)
```

**The kernel pts kobject is what makes the seam realizable** (round-1 F1/F2 —
the load-bearing correction). The seam needs a kernel-side pts identity that BOTH
the server's `SYS_TTY_SIGNAL` and the slave's controlling-terminal acquisition +
`tcsetpgrp` name — otherwise the kernel-owned `fg_pgid` has no write path (the
pts `ctl` file is an OPAQUE 9P Twrite to the userspace server; the kernel is only
the 9P transport and never inspects it — the earlier "`tcsetpgrp` → a pts ctl
write, like `tcsetattr` → consctl" analogy was FALSE: `consctl` is a *kernel* Dev
[`devdev.c`] the kernel naturally mediates, a pts ctl is not). So:

- **The `KObj_Pts` correlation is SERVER-MEDIATED, at both ends** (round-2 R2-F1
  — the kernel does NOT inspect 9P opens, so "mint kernel-mediated at ptmx-open"
  is UNREALIZABLE, the very opacity break F1 rejected; it is deleted). ptyfs
  registers a `(ptyfs-connection, qid) → KObj_Pts` mapping with the kernel at
  BOTH the master mint AND each slave serve — the only opacity-preserving shape:
  - `SYS_PTY_REGISTER(master_fd) → kernel_pts_id` mints the gen-stamped
    `KObj_Pts` and records the master-side `(connection, master_qid)`.
  - when ptyfs serves a `/dev/pts/<n>` slave open, it registers that slave's
    `(connection, slave_qid) → KObj_Pts` too. So a later slave fd → `KObj_Pts`
    resolution is a **kernel lookup keyed on the ptyfs connection + the fd's qid**
    (the fd is a `KOBJ_SPOOR` on the ptyfs dev9p session — the kernel already
    holds the (connection, qid), the Weft/dev9p grant-is-the-share correlation).
  The kobject holds the controlling-terminal binding `(session S, fg_pgid, gen)`
  — kernel state, never server-held. **The gen threads every `SYS_TTY_SIGNAL`
  (F11).**
- **`SYS_PTY_REGISTER`'s authority anchor** (round-2 R2-F4 — else registration
  IS the ungated authority the seam rests on): the caller must be the ptyfs
  connection that MINTED the pts (the kernel correlates by connection, above),
  and `master_fd` must be a live pts-master `KOBJ_SPOOR` on that connection. So
  `SYS_TTY_SIGNAL`'s "the registered server owning that pts" gate is anchored to
  the minting connection, not a bare assertion — the netd-owns-its-flows analog
  made concrete. (The single-trusted-ptyfs deployment is the v1.0 assumption; a
  second ptyfs cannot register a pts in another's namespace — the connection
  correlation forbids it.)
- **`tcsetpgrp`/`tcgetpgrp` + controlling-terminal acquisition are KERNEL
  syscalls keyed on `KObj_Pts`** (resolved from the pts fd via the server-
  registered (connection, qid) lookup) — NOT server-served pts ctl writes. Only
  `termios`/`winsize` stay on the server-served pts ctl (they carry no security
  routing). This keeps P1 intact (the server still owns the rings + cooking +
  termios + winsize — the byte/cooking engine; only the security-routing triple
  is kernel).

**The signal seam is the load-bearing safety property.** The server can NEVER
name a process group — it can only report "a signal-class event occurred on a
pts I serve." `SYS_TTY_SIGNAL(kernel_pts_id, gen, class)` is gated: the caller
must be the registered `ptyfs` server owning that pts, and the kernel does the
routing — `KObj_Pts → its controlling session → that session's fg_pgid → deliver
the note to that pgrp`. So a compromised/buggy ptyfs can, at worst, signal the
foreground groups of the terminals it *already* serves — it cannot reach an
arbitrary Proc or pgrp. The pty analog of netd owning only its `/net` flows
(I-1/I-5). **The seam is NOT the only path to a STOP/CONT/HUP disposition, though**
— those notes are kernel-synthetic-only (§4, round-1 F4), so no ordinary
`SYS_POSTNOTE` reaches them. (Rejected: a generic `SYS_PGRP_SIGNAL(pgid, sig)`
the server calls — ambient authority, I-22.)

**Controlling-terminal acquisition** (the POSIX dance, KERNEL syscall on
`kernel_pts_id`): a session leader (`setsid` → new session, no controlling tty)
that opens a pts slave with neither `O_NOCTTY` nor an existing controlling tty,
**AND where that pts is not already any other session's controlling terminal**
(round-1 F7 — the anti-steal guard; a second such open inherits, never steals;
explicit `TIOCSCTTY` stealing is unbuilt/fail-closed), acquires it: the kernel
binds `session S ↔ KObj_Pts` and sets `fg_pgid = the leader's pgid`.
`tcsetpgrp(pts_fd, pgid)` updates `fg_pgid` (kernel-checked: the caller is in
session S and pgid is a pgrp in S); `tcgetpgrp` reads it — both KERNEL syscalls
resolving the pts fd → `KObj_Pts`, never a server round-trip and never
server-held security state.

---

## 4. The kernel surface (new; PTY-1)

**`struct Proc` fields**: `u32 sid` (session id = the session-leader's pid) +
`u32 pgid` (process-group id = the group-leader's pid). Inherited across
`rfork`/spawn from the parent (a child joins its parent's session + group);
`_Static_assert`-pinned offsets.

**Syscalls** (the POSIX pgrp/session membership — kernel because `wait()` +
signal routing need it):
- `SYS_SETSID` → new session (caller becomes leader: `sid = pgid = pid`), no
  controlling terminal; fails if the caller is already a pgrp leader (POSIX).
- `SYS_SETPGID(pid, pgid)` → move a Proc into a pgrp in its session (the
  self-or-child, same-session, not-a-session-leader POSIX rules).
- `SYS_GETPGID(pid)` / `SYS_GETSID(pid)` → reads.
- `tcsetpgrp`/`tcgetpgrp` + controlling-terminal acquisition are **KERNEL
  syscalls keyed on `KObj_Pts`** (§3, round-1 F1/F2 — NOT server-served ctl
  writes).
- **`SYS_WAIT_PID` gains `WUNTRACED`/`WCONTINUED` + the pgrp selectors**
  (`want_pid == 0` = my pgrp, `< -1` = a named pgrp) — the `wait_pid_for`
  extension (round-1 F5). WITHOUT this a shell cannot detect a `^Z`-stopped
  child (`waitpid` never returns on a stop), so job control is non-functional
  and the PTY-4 gate cannot pass; a stopped/continued child becomes
  waitpid-reportable. **Pulled forward into PTY-1** (a real current-arc
  dependency, not a seam). **The composition (round-2 R2-F6) — a PTY-1 audit
  obligation:** the report is NOT a reap — a `WUNTRACED` stop-report /
  `WCONTINUED` continue-report returns the child's status WITHOUT running the
  `wait_pid_for` teardown (proc_unlink_child / on_cpu-spin / thread_free /
  proc_free); ONLY an exit reaps. A child STOPPING (setting `job_stop_req`) is a
  NEW wake trigger on the parent's `wait_pid_for` rendez — a fresh I-9
  register-then-observe edge (today the rendez wakes only on child *exit*).
  `WCONTINUED` needs a per-child continued-since-last-wait latch (the Linux
  `CLD_CONTINUED` shape). The pgrp selector must handle a child `setpgid`-leaving
  the waited pgrp mid-wait.

**Note-to-pgrp delivery**: generalize `proc_console_post_interrupt` (single
`g_console_owner`) to `notes_post_pgrp(pgid, note)` — deliver a note to every
Proc in a pgrp, under `g_proc_table_lock`, exactly-once per Proc (the I-19
ordering + N-2 consumed-exactly-once composed across the group). The
`g_console_owner` path stays for the physical console (which has no pts); the pts
path routes through the controlling-terminal → fg_pgid lookup.

**New note names + bits** (append-only, ABI — the `snare:*`/errno registry
discipline, ERRORS.md): `tty:winch` (SIGWINCH — resize), `tty:susp` (SIGTSTP —
the default-stop disposition), `tty:cont` (SIGCONT — resume), `tty:quit`
(SIGQUIT), `tty:hup` (SIGHUP — controlling-terminal hangup / session-leader
death). `interrupt` (SIGINT) already exists. Default dispositions:
`interrupt`/`tty:quit` terminate (LS-5 family); `tty:susp` STOPS; `tty:cont`
resumes; `tty:hup` terminates; `tty:winch` is ignored-by-default. **The whole
`tty:*` family is KERNEL-SYNTHETIC-ONLY on the POST axis — `notes_post` REJECTS a
userspace `SYS_POSTNOTE` of a `tty:`-prefixed name, exactly as it rejects
`snare:*`** (round-1 F4 + F15). WITHOUT this, `tty:cont` would be postable via the
parent-only `SYS_POSTNOTE` gate (parent-only, no `CAP_DEBUG`), letting an
unprivileged parent `cont` a debugger-stopped child = an I-39 leak.

**But `tty:*` is a NEW note CLASS — kernel-only-POST *and* CATCHABLE — distinct
from `snare:*` (kernel-only-post AND uncatchable-terminate)** (round-2 R2-F3, the
unresolved round-1 SA-5). POSIX `SIGTSTP`/`SIGWINCH`/`SIGCONT` are catchable +
maskable (bash/vim/tmux install `SIGTSTP` handlers to save terminal state before
stopping; a program may `SIG_IGN` it). So the DELIVERY axis is the LS-5 pattern:
`SYS_TTY_SIGNAL`→`tty:susp`/`tty:quit` applies its **default disposition (STOP /
terminate) ONLY when the target Proc has no handler for it and it is unmasked**
(the `notes_interrupt_should_terminate_locked` analog); a CAUGHT `tty:susp` is
delivered to the async handler and does **NOT** set `job_stop_req` (the program
suspends itself, or not, on its own terms), and a masked one defers. An
uncatchable `tty:susp` would fail the PTY-4 gate itself (tmux/bash catch it).
`tty:winch`/`tty:cont` are likewise catchable (winch ignored-if-uncaught; cont's
resume is the kernel stop-clear, delivered as a note the program may also catch).
A Proc signalling its OWN pgrp still uses ordinary `kill` (the standard non-`tty:`
authority).

**The generalized stopped-state** (P3 — audit-bearing, I-39): the debug arc's
fully-stopped thread-state (a thread parked on a rendez, resumed under
`g_proc_table_lock`) gets a **second, non-`CAP_DEBUG` entry**. **The as-built
stop is a SINGLE `debug_stop_req` flag (`proc.h`); the job-control stop MUST add
an INDEPENDENT `job_stop_req` owner** (round-1 F3 — NOT a reuse of the one flag):
a thread parks iff `debug_stop_req ∨ job_stop_req`, and each resume clears ONLY
its own owner (`tty:cont` clears `job_stop_req`, never `debug_stop_req`; the
debugger's resume clears only `debug_stop_req`). Reusing the single flag would
make `tty:cont` run a debugger-stopped thread — precisely the `BUGGY_DOUBLE_STOP`
counterexample (`pty.tla`), which the spec's two-owner `stopOwners` set is the
contract against. A `tty:susp` parks the whole fg group's threads; a `tty:cont`
resumes them.

**`job_stop_req` MUST be threaded through EVERY site that reads `debug_stop_req`
today** (round-2 R2-F2 — the load-bearing realization detail, NOT just the abstract
park predicate): the `sleep`/`tsleep` stop detours (`kernel/sched.c`), the
`el0_return_stop_check` + `debug_stop_wake_cond` (`kernel/proc.c`), AND — the
sharpest — **the 8c-3 elected-9P-reader-role release** (`kernel/9p_client.c::client_stop_pending`,
which today reads `debug_stop_req` ONLY). Miss it and an everyday **unprivileged
Ctrl-Z of a fg child blocked as the elected reader on the shared SYSTEM-Stratum
dev9p client (`/bin`,`/lib`) freezes those trees for every survivor Proc until
`fg`** — the EXACT #89/8c-3 bug, re-opened via a flag the audited machinery does
not read. So the job stop must ALSO release + re-elect the reader role, exactly as
8c-3 makes the debug stop do. **SEQUENCING: PTY-1's job stop composes with 8c-3's
reader-release mechanism, which is LIVE/uncommitted on the main track — PTY-1 is
sequenced AFTER 8c-3 lands, and generalizes its `debug_stop_req` gate to the
`debug_stop_req ∨ job_stop_req` disjunction.** (`pty_stop.tla` models the stop
OWNERSHIP algebra — the per-owner clear = the F3 correctness; the PARK PREDICATE +
the reader-role fan-out are the `debug_stop.tla`/8c-3 park domain + the PTY-1
audit, not re-modeled in the ownership sibling.) The `CAP_DEBUG` gate stays on the *debugger* entry (I-39's
`CTL_VERB_STOP` via `/proc/<pid>/ctl`); the job-control entry's authority is the
kernel-synthetic `tty:*` gate + the tty seam (§3) — you can only Ctrl-Z the fg
group of a terminal you serve, and no ordinary `SYS_POSTNOTE` reaches `tty:cont`
(F4). **The composition obligation (prosecute hard): a job stop + a debug stop of
the same thread must not corrupt the shared stopped-state** (double-stop /
stop-vs-resume / the reap-vs-stop + the 8c-2 nested-sleep detour interaction) —
the audit re-validates I-39 under the new entry, and **`specs/pty_stop.tla` (the
focused stop-composition sibling, the `debug_stop.tla` precedent) models it
(round-1 F6): the death-wins-over-job-stop leg (`DeathWinsOverJobStop` +
`BUGGY_DEATH_BLOCKED`) + the cook↔stop linkage (a `CookSusp` action, so a cooked
Ctrl-Z produces a STOP not a byte/signal) + `StopCompatI39` composed with both —
TLC-green; step-vs-resume composes `debug_step.tla`.**

---

### 4.1 A job at birth (operator vote 101, 2026-11-13)

A shell that spawns a child and then moves it with `SYS_SETPGID` leaves a time in which the child runs in the shell's own
group, and a second one before the terminal is handed over. A `^C` or `^Z` in either misses the job and reaches the shell.
`SPAWN_EXT_JOB`, a tail of `SYS_SPAWN_FULL_ARGV`, closes both:

| Field | Meaning |
|---|---|
| `pgid` | 0: the child leads a new group. Else the group it joins |
| `job_flags` | `SPAWN_JOB_FOREGROUND`: the child's group takes the terminal. `SPAWN_JOB_MINT_IF_GONE`: a group with no live member left becomes a new group, led by the child |
| `tty_fd` | the spawner's terminal, with FOREGROUND only |
| `job_reserved` | 0 |

**The rules are the ones that exist.** The group follows `SYS_SETPGID`'s (a live member in the spawner's session, else
`-T_E_ACCES`), the terminal `SYS_TTY_SET_FG`'s (it controls the spawner's session). The tail gives no authority: the spawner
could make both calls a moment later.

**When each is judged.** The terminal before a child exists, so that a refusal costs nothing. The group in the hold of
`g_proc_table_lock` that links the child, so that it cannot lose its last member between the question and the answer. The
session and the group a child inherits are read in that hold too: `setsid` writes both words under this lock, and a copy
taken outside it could pair the old session with the new group. The terminal is given over after the child is linked and
before its first thread is made ready, under the process table lock and then `g_pts_lock`, which is the order everywhere
else. A terminal that ends in between is skipped: the child is in its group, and its reads see the hang-up.

**What a refusal leaves.** No child, no handle and no page, and no number is answered. The ids drawn for the child are spent:
it is made whole before the group is judged, and an id is never used again.

**Not here.** A new session at birth is not part of the vote, and a spawn that asks for one with
`SPAWN_PERM_SESSION_HANGUP` may not carry this tail (`-T_E_INVAL`): a child that already leads a group cannot start a
session, and the hangup would not be armed. A read from the background is 4.2; it finds the group and the terminal already
right.

**The models.** `pty.tla` and `pty_stop.tla` have one foreground group, fixed for the whole run, and no birth. No action of
theirs changes, so there is nothing to run again; what this section claims is held by the kernel tests `spawn_job.*` and
`pts.interaction_wakes_for_a_birth`.

### 4.2 A read from the background (operator votes 10, 11 and 12, 2026-12-25)

**The defect.** A read of an empty terminal waited at ptyfs, and ptyfs gave the next bytes to the first read that waited,
whoever had sent it. `^Z` stops `cat` in the kernel and leaves its read at the server, so the next line typed at the shell
went to the stopped `cat`. A check at the start of a read does not cure that: this read started in the foreground.

**The rule.** A program reads its controlling terminal only while its group is the foreground group, and no read that can
take bytes waits at the server. The terminal's slave file says when it has bytes, as a socket's file does. A read goes:

1. **Ask.** Is this the terminal that controls the caller's session, and is another group in the foreground? Then the read
   is from the background, below. Any other terminal has no job control for this caller, and its read waits at the server
   as before.
2. **Read without waiting** (`P9_DATA_NOWAIT`). Bytes, end of input or an error is the answer.
3. **Wait** for readiness, which takes nothing. The wait also ends when the Proc is continued after a stop, so a reader
   resumed by `bg` stops again at once and not at the next key. Then from 1.

A stopped thread does not ask: it parks first. And a read that has asked, but has not left for the server when the stop
comes, for want of a tag or of room in the request ring, is taken back and starts again from 1, also when the stop is over
before the reader has run. The stop can last for hours, and by its end the terminal may be the shell's.

`O_NONBLOCK` ends at 2 with EAGAIN. A death or a caught note ends 3, as it ends a poll.

**A read from the background** posts the note `tty:ttin` (SIGTTIN, 21) to the caller's group, as `^Z` posts `tty:susp`:

| The member | What happens |
|---|---|
| default | it stops; the parent's wait reports a stop by 21. The reader asks again when it is continued |
| has a handler | the note; the reader's call ends with EINTR, or starts again if the handler says so |
| reads its own notes | the note; the reader's call ends with EIO, for nothing would stop it from reading again |

A caught note goes before a stop: a reader that finds itself behind with one queued ends with EINTR, so that its handler
runs, and stops at its next question. Otherwise `kill` on a stopped job, which is the note and then a continue, would only
stop it again, with the note still queued.

The read fails with EIO and posts nothing when the caller ignores the note, when the reading thread masks the `tty` family,
or when the group is orphaned: nobody could continue it. Whether the caller is behind is asked again in the hold of the
process-table lock that stops the group. An `fg` may have put it in front since, and as the job was not stopped, that
continue did nothing and no other comes: it would stand in front, stopped. (Linux leaves that window open.) A native program that masks the family only to wait for one of its
notes (`PollNote`: prowl, quarry) is meant to stop like any other, so kaua reads once more with the family let in.

A program that polls the terminal is woken by the shell's keys too, and is stopped by the read that follows. After `fg` those
keys are gone. It reads without waiting, then, or the next key is what it waits for and not its poll.

**What ptyfs answers.** The slave file carries `P9_QTPOLL`. A Tread with `P9_DATA_READY` is the readiness request that
`<n>ready` takes; `P9_DATA_NOWAIT` turns a wait into EAGAIN; any other mark but those of a long write is refused. A poll of
the terminal itself is therefore true now. It used to say "ready" always. "Writable" means room for two bytes, for a
newline becomes two. The mark means elsewhere that a file's bytes may be one message, which the kernel never cuts; a
terminal's are a row, so with no memory to stage a long request it goes on in smaller ones.

**A Loom read** is one request and cannot ask twice. One that would wait on the caller's controlling terminal is refused
(EINVAL); with `P9_DATA_NOWAIT` it is asked once, at the submit, and a background one ends with EIO. A ring whose creator
is gone has nobody to ask about, and is refused as from the background.

**What is left open, and is the same on Linux.** A read that asked and is on its way when `^Z` arrives may still take bytes
typed right behind the key. A stopped program has no such read: its request was answered before it parked, or was
taken back.

**The shell.** ut gives a background job the terminal as its input, and says `Stopped (tty input)` for a job that this
stops.

**Not here:** SIGTTOU, output from the background (off by default elsewhere too).

**The model** is `specs/pty_read.tla`: a shell, a job, a server with a queue, keys, stop and continue. While the job is
stopped no request of it that can take bytes is at the server, a line typed at the shell goes to the shell, and no job
stands stopped in front with nobody to continue it. Its red configurations: a read that waits at the server; no second
question after the wait; no end of the wait at a continue; a read sent after a stop that it met unsent; a stop on an old
answer; a continue that lifts the stop before it leaves its mark.

### 4.3 A hand-over that names the group it expects (operator vote 7 of 2026-12-26)

**The defect.** A shell that starts inside another job looks who has the terminal and then takes it. A `^Z` between the two
stops the job, and the outer shell takes its terminal back. The inner shell's second step then takes it away again, for a
group that nobody waits for. The outer shell finds itself in the background and its session can end. POSIX has no cure:
`tcsetpgrp` seats whatever it is told.

**The form.** The second word of `SYS_TTY_SET_FG` is the group in its low half. Its high half was always zero and is now the
group that must have the terminal for the call to do anything; zero is the form that exists, which asks nothing.

| Word | Meaning |
|---|---|
| `pgid` | as before: seat `pgid` |
| `expected << 32 \| pgid` | seat `pgid` if `expected` is in front, else `-T_E_BUSY` with nothing changed |

The comparison and the seat are one hold of `g_pts_lock`, which every other change of the foreground group takes, the
seat for a child at its birth (4.1) among them. The refusal comes last: a caller that may not seat a group is told that,
and learns nothing of who is in front. `expected` need not have a live member, for a group in front can have ended. Each
half is a positive 32-bit number, and any other word stays `-T_E_INVAL`, a sign-extended negative group included.

It gives no authority. The caller could seat the group without the question.

**The shell** uses it where it looked first: to take the terminal when it starts, expecting the group it was started in (its
own where it leads that one), and to give it back when it leaves, expecting its own. It takes the terminal back from a
job without the question, as before: the job may have passed it to a group that has since ended.

**Not here:** no Pouch or Linux call asks for the new form.

**The models.** `pty.tla` and `pty_stop.tla` have one foreground group, fixed for the whole run; nothing in them changes. The
rule is held by `pts.tty_set_get_fg_matrix` and `pts.tty_groups_word`.

## 5. The userspace `ptyfs` server (PTY-2)

A native `libthyla-rs` Proc, **joey-spawned directly with
`T_SPAWN_PERM_MAY_POST_SERVICE`** (the corvus precedent -- NOT the warden: the
warden is hardware-device-bind driven, intersecting DTB device-node resources into
an allowance, and `ptyfs` owns no hardware, so the warden does not fit a device-less
service), posting `/srv/ptyfs`. joey mounts ptyfs's tree at **`/dev/pts`** -- a
`devdev` synthetic mount-point **directory** child (the `devhw` `/hw/pci`
precedent) -- with the clone file *inside* it at `/dev/pts/ptmx` (the Linux-devpts
shape). The POSIX `/dev/ptmx` master path is a PTY-3 concern (a symlink or a
file-mount, deferred until symlinks) because **union-mount *walking* is unbuilt at
v1.0** (`kernel/territory.c`: `MBEFORE`/`MAFTER` are recorded but treated as "append
an entry"; union walking is Phase 5+), so a single directory mount at `/dev/pts` --
not a union over the occupied `/dev` -- is the realizable placement.

*As-built (PTY-2a-1)*: the server + the two byte rings + the Plan 9 clone-mint +
`SYS_PTY_REGISTER` + the deferred multi-waiter read + the in-server ring selftest
are landed; joey spawns it with a bounded liveness connect that gates a silent
selftest failure.

*As-built (PTY-2a-2)*: the `devdev` synthetic `pts` mount-stub child
(`DEV_KIND_PTS`, an empty QTDIR — reference/109-devdev.md) + joey's
`t_mount("/dev/pts", MREPL)` of the ptyfs devpts tree (fresh open=connect of
`/srv/ptyfs`; boot-fatal on any failure, since ptyfs has no hardware/external
dependency) + the boot-fatal master/slave round-trip probe — the FIRST real
client: ptmx clone-mint (the kernel accepts the differing Rlopen qid),
`SYS_PTY_REGISTER` MINT/SLAVE/FREE live, Treaddir over the mount finds the
minted slave, both ring directions, master-close→slave-EOF. The line discipline
is PTY-2b.

*As-built (PTY-2b)*: the per-pts `Ldisc` — the five-flag word + the ICANON
assembly line + the collected-signal set folded into `Pts` (`tio`/`line`/
`sigs`); the input cook (`master_write`: ICRNL → ISIG [the standard
VINTR/VQUIT/VSUSP trio → `SYS_TTY_SIGNAL` INT/QUIT/TSTP, consumed, never a
byte, never echoed] → ICANON [erase takes a letter of UTF-8, `\b \b` per column, NL flushes the line WITH
its newline; a control byte echoes as `^X`; overflow past `LINE_MAX`=4095 (N_TTY's)
drops un-echoed; a read ends at its line] → raw); the output cook
(`slave_write`: ONLCR, pair-atomic back-pressure); the single `echo()`
chokepoint (echo rides the output transform toward the master; ECHO-off is the
hard no-leak guarantee, per-pts). **A fresh pts is FULL COOKED**
(`TIO_DEFAULT` = ICANON|ECHO|ISIG|ICRNL|ONLCR — the Linux fresh-pts posture;
the "CONS_ICANON-default" above realized as the cooked set; the kernel
console's ISIG-only boot word is a console posture, not the pts one). Ring-full
policy: the echo DROPS on full (the best-effort echo — the cons reference
posture); the raw input, the output path and a cooked flush back-pressure via a
short count (the 2a contract), a flush whole or not at all, its newline
re-offered (the console's #129). `h_write` raises the
collected classes AFTER the ring work (the syscall stays out of the pure cook,
so the selftest asserts classes directly). The selftest carries the full
cooked truth table (ICRNL+flush+echo+ONLCR, assembly-holds, erase + empty-line
erase, the ISIG trio, ECHO-off no-leak, raw+ISIG, output ONLCR, line
overflow); the boot probe drives the cooked default live (master `"ping\r"` →
slave `"ping\n"`; the master's read sees the echo `"ping\r\n"` then `"pong"`).
The per-pts **ctl surface to change the word is PTY-2c** (`set_tio` is landed;
a write that CLEARS ICANON delivers the half-assembled line to the slave — see
"Mode writes deliver, never discard" below; it used to reset the assembly, the
TCSAFLUSH posture, until 2026-08-17).

*As-built (PTY-2c)*: the per-pts ctl at **`/dev/pts/<n>ctl`** (the Plan 9
suffix-ctl idiom — `eia0`/`eia0ctl` — so the flat Linux-devpts slave names
stay POSIX-intact; a ctl fid holds the slot ref but is **not** an EOF-counted
endpoint). The grammar = the LS-8b consctl grammar per-pts (`+name`/`-name`
over the five flags; ALL tokens validated before ANY applied — one malformed
token rejects the whole write, the tcsetattr-atomic posture; a write that
clears ICANON DELIVERS the pending fragment to the slave, any other write leaves
the assembly alone — see below) **+ the winsize op** `winsize <cols> <rows>`
(decimal ≤ 65535; stores the per-pts winsize and raises
`SYS_TTY_SIGNAL(WINCH)` **iff the size changed** — the Linux TIOCSWINSZ
behavior; the kernel routes `tty:winch` to the fg pgrp). Read-back is one
line: `+icanon +echo +isig +icrnl +onlcr winsize C R\n`. **ptsname** needs no
new surface: `t_stat.qid_path` carries the 9P qid verbatim, and a ptyfs
endpoint qid encodes `PTS_FLAG(bit 40) | N<<8 | filekind` — so
`ptsname(master_fd)` = the fstat qid decode (the boot probe proves it live;
the PTY-3 pouch `ptsname()` implements exactly this; the qid encoding is
thereby a documented ptyfs client contract). The boot probe drives the ctl
live: the `-echo` **no-leak proof without a blocking read** (type a line under
`-echo`, then `+echo` and type another — the master's next drain shows ONLY
the second line's echo) + the winsize round-trip via `t_pread` (the ctl fd's
cursor advanced with the writes — positioned read from 0).

**Mode writes deliver, never discard (design change 2026-08-17; supersedes the
"a flag apply resets the assembly = TCSAFLUSH" posture above and the LS-8b
audit-F1 remedy it copied).** The posture was: ANY consctl / pts-ctl flag write
zeroes the canonical assembly line, so a canonical→raw→canonical flip can never
strand a fragment that prepends the next line, on the premise that "no current
consumer flips mid-line (login flips between completed reads; ut at prompt
boundaries)". The premise is false for the pts: a job-control `ut` writes
`CHILD_MODE` (+icanon +echo) around every foreground job and `PROMPT_MODE`
(-icanon -echo) at the next prompt, and any input that lands between the job's
last output and that re-arm — a pasted second line, a script driving the pts,
LS-CI's `send` right after the previous command's output — is assembled and
ECHOED by the cooked ldisc and then DISCARDED by the mode write, PARTIALLY:
`sleep 30\r` arrived as `sle` (echoed, dropped) + `ep 30\r` (delivered to the
raw editor and executed). Measured on LS-CI `pty-4` (`build/ls-ci-pty-4.
attempt1.steps`, the failure-time probe of `11173762`), which had burned
retries on exactly this for a day. Data loss plus a different command run.

The heritage and the SOTA agree on the replacement, and it is what this section
now specifies: **a mode write that clears ICANON delivers the pending fragment
to the reader as raw bytes (no newline appended); a mode write that leaves
ICANON as it was — including a canonical→canonical `-echo`/`+echo` — leaves the
assembly untouched; a raw→canonical write has nothing pending by construction.**
Plan 9's `devcons` does precisely this on `rawon` (the "clumsy hack" zero byte
makes `consread` push `kbd.line[0..x]` to `lineq` — "flush output on rawoff ->
rawon"); Linux's `n_tty_set_termios` never discards on a canon change (clearing
ICANON makes the partial line readable as-is; setting it pushes pending bytes
as a line), and TCSAFLUSH is a CALLER-chosen flush that bash/readline
deliberately do not use (`TCSADRAIN`). The LS-8b F1 hazard stays closed, by a
different mechanism: canonical→raw can no longer strand a fragment because it
delivers it, and canonical→canonical is not a stranding — it is the same line
continuing (type-ahead into a `-echo` password prompt behaves as on Linux).
Byte conservation — I-20's stated property (`consumed = dataProduced +
sigCount`) — now holds across a mode write too; `pty.tla` models cooking one
char to one byte and is below the assembly, so it is unchanged. Both ldiscs
carry the rule (kernel `cons_set_mode_cmd` + `cons_test_set_termios`; ptyfs
`ctl_apply` + `set_tio`); a mode-change delivery into a full ring is a real
drop and gets its own counter (`rx_drop_modeflush`, the #95 rule). Not built:
an explicit flush verb (POSIX `TCSAFLUSH` / `tcflush(TCIFLUSH)` on request) —
pouch's `TCSETS`/`TCSETSW`/`TCSETSF` all map to the one mode write, which now
behaves like `TCSANOW`; a program that needs a real input flush has no spelling
for it, which is a fidelity gap of the previous posture too (it flushed
unasked) and is recorded rather than built.

**The terminal is the command's from the accepted line (2026-11-03).** A
raw→canonical write delivers nothing and reinterprets nothing, on Linux as here,
so a key that lands under `PROMPT_MODE` stays as it was typed: an Enter is a bare
CR in the ring, and a line reader goes on waiting. So the length of the window
between Enter and `CHILD_MODE` is a behaviour. Readline makes it almost nothing by
giving the tty back at accept, before it parses or spawns; ut used to write
`CHILD_MODE` after the spawn, and `PROMPT_MODE` after each job, so the window was a
whole spawn and came back between the commands of a line. `ut` now writes
`CHILD_MODE` as the first act of an accepted line and `PROMPT_MODE` just before the
next prompt, and a job writes no mode of its own, because it can already be running
and have set some. Under job control it also reads one byte per read, as readline
does, because bytes a shell has read cannot go back to the command they were typed
for. `ls-ut-paste` is the witness: it presses a line's `go` after the fetch ends, and
the shell ends the fetch after the write, so the ordering is by construction and not
by a pause. What is already in the ring when the write lands keeps its bare CR, on
Linux as here.

**ISIG characters DISCARD the pending line (2026-08-17, operator-voted; the
ccb597b8 round's F5).** POSIX termios (NOFLSH clear, the default) performs "the
normal flush of the input and output queues associated with the INTR, QUIT and
SUSP characters"; Linux `n_tty_receive_signal_char` flushes the read buffer.
The old unconditional mode-write reset MASKED this: type-ahead into a
foreground job followed by ^C was thrown away by the shell's PROMPT-mode re-arm,
by accident. Delivery made it visible — `rm -rf x` typed into a job, then ^C to
abandon it, arrived at the next prompt as pre-typed input. The rule now, in both
ldiscs: **an ISIG-consumed signal character (kernel console: Ctrl-C; pts:
VINTR/VQUIT/VSUSP) received in canonical mode discards the pending
canonical assembly. It is an explicit I-20 DISPOSITION of those bytes, like an
erase — not a drop, not counted; the ISIG cooking itself (raise the signal,
never a byte, never an echo) is unchanged.** Deliberately NARROWER than POSIX's
full flush, and recorded as such: complete lines already committed to the ring
by Enter stay (the user finished them -- and so they WILL run at the next
prompt: `rm -rf x<Enter>` typed at a foreground job that never reads it, then
^C, executes where Linux's full flush would have discarded it; the exposure
is the residual of the narrowing), and the OUTPUT queue is never
discarded (the kernel console's TX ring carries kernel diagnostics no signal
character may eat; a pts's s2m carries the job's last output the shell is
about to read). Plan 9's `devcons` has no such flush — this is a POSIX-shape
choice, made because both ldiscs already model termios and every consumer of
a pts is a POSIX program. Behind a terminator the ring refused, in one write, the
signal does not wait for a reader that may never come: that line is still the
pending assembly, and what the write held between them was never committed, so
they share the disposition (ptyfs, and the console's feed). Raw mode has no
assembly and no such disposition: a signal behind a byte the ring cannot take
waits its turn, because counting past that byte would leave a hole in the stream
the reader cannot see (`CookData`, `SignalXorByte`; Linux's `n_tty` keeps it in
order too). Alone, it goes. Operator vote 74 (2026-11-06) kept this order over POSIX's
counted discard: a raw-mode program that stops reading is left by closing its terminal
(the hangup) or by the SAK, never by skipping the bytes ahead of the signal. Tests: `cons.cook_isig_discards_pending_line` and
`cons.feed_intr_behind_refused_line` (kernel) and ptyfs selftest leg (e4) and
step 12 pin it in each ldisc.

**Ctrl-D ends the input, in line mode (operator vote, 2026-12-26).** Until then no
terminal here had such a key: `cat` at a prompt ended only by ^C. Plan 9's `devcons`
sends the line it has when it meets ^D, without the ^D, and an empty line makes a
read of no bytes; POSIX's VEOF is the same rule, and N_TTY and the BSDs have it. So,
in both ldiscs, with ICANON set:

- **^D commits what is typed as Enter does, without a newline and without itself.**
  A read ends there. With nothing typed since the last line, the read returns 0, the
  end of the input. That is one read's answer, not a state of the terminal: the next
  read waits for the next line. ^D after text gives that text at once, and a second
  ^D ends the input.
- **It is not echoed**, and it is no signal: ISIG does not matter to it.
- **A read that has taken everything before the mark takes the mark with it**, also
  when the text filled its buffer to the byte. Else a reader whose buffer is as long
  as the line would find an end of input that nobody typed (N_TTY's `*nr + 1`).
- **It takes one place in the ring**, so a held-down ^D is bounded as any key is, and
  one that does not fit, with its line, is refused and re-offered as a newline is
  (the console's #129). A mark alone makes the terminal readable to `poll`: the read
  returns at once.

**The mark goes with line mode.** A write that clears ICANON takes the marks nobody
has read out of the ring; the text before them stays and is delivered. With ICANON
clear ^D is a key like any other, which nora and ut's line editor get as they did.
Without this rule a ^D at a job that does not read (`sleep 30`) would wait in the ring
for the shell's raw prompt, be the key that ends a session there, and log its user
out; after a ^C too, which leaves committed lines where they are. The systems differ:
on Linux the raw reader finds a NUL in its place, which a line editor ignores; on the
BSDs it finds the ^D, and the shell ends. It is a disposition of the key (I-20), as an
erase is: not a drop, and not counted. What it says is about a line-mode reader's
input, and there is none any more.

The rule follows the key and not the ring. A ^D that a full ring kept out was typed in
line mode too, and goes with that line mode as the marks do: it does not reach the raw
prompt that comes next, and it does not end the input of the job after that. The console
marks it as it goes to the serial side queue, and takes the marked ones out of the queue
too. A ^D that came in a write waits with its writer, a terminal's window or the console's
renderer. Those keep what was refused, with later keys behind it, and offer the whole again
(`ptyhold::typed`, `feed_drain_with`; at most 4096 bytes for a program that does not read,
the newest dropped). So ptyfs and the console's feed keep the length and a sum of what a line
mode refused, and a write that begins with those bytes is that offer. A terminal's window can
hold more while its program may still read, so ptyfs keeps the sum of the first 4096 as well:
the offer comes whole or cut to those. Another writer may have dropped them: what it sends then
is new, unless it is the same bytes, which costs one ^D. A SAK makes the console forget what it
kept, for the renderer that is refused in an episode drops what it holds. One typed in raw mode carries no mark: like
the text around it, it is what the mode that takes it makes of it. And a trusted episode
that its authority leaves in a line mode takes all that nobody has read with it, whichever
mode it began in: the marks, the lines, the unfinished line, and what waits in the side
queue. So does one whose authority is gone, in any mode. What was typed to the authority
there is not handed to whoever reads next.

A mode write can thus empty the console's ring without a reader, so it also moves
what waits in the serial side queue (vote 73), whose promise was that a queue with
something in it means a ring with something in it.

`c_cc[VEOF]` is 4 in both termios views, Pouch's and the Linux phenotype's, and cannot
be set to another key, as the signal keys cannot. No other editing key comes with this
one (VKILL, VWERASE).

*As-built (PTY-2d)*: the teardown legs. Drain-then-EOF was structural since 2a
(`ring_drain` serves Data while non-empty regardless of the peer's closure;
Eof only on empty+peer-closed) — 2d adds the **HUP raise**: `open_dec` reports
the `n_master` 1→0 edge and `Conn::close_endpoint` (now the single
opened-endpoint drop path: clunk / rebind / connection teardown / Tversion
reset — a dying emulator connection IS carrier loss) raises
`SYS_TTY_SIGNAL(HUP)` before the unref, which the kernel routes dual-target
(fg pgrp + session leader, PTY-1d). **HupAtMostOnce is by construction**:
exactly one master fd per pts can ever exist (masters are mint-only — no walk
resolves a master path, 9P forbids walking FROM an opened fid so the master
fid cannot be cloned, and a walk to an existing newfid is rejected), so the
edge fires at most once per pts lifetime. A slave close is never a hup edge
(the master just reads EOF — POSIX). A slave's write with no master left is
refused, `EIO`, as on Linux, also when the ring has room and when the write was
parked before: nobody will read it (selftest `selftest_gone_master`). The
mint-rollback path keeps the raw
`open_dec` (a failed mint is not carrier loss). The pts free + registry FREE
at last-unref and the kernel gen guard were live since 2a. The selftest pins
the edge algebra (edge-once, saturated-re-dec silent, slave-close silent,
queued-bytes drain-then-EOF both directions); the boot probe drives
queued-line drain-then-EOF live. The live HUP *delivery* (a controlling
session observing `tty:hup`) is the 2e E2E.

*As-built (PTY-2e — the arc close)*: the `/bin/pty-probe` openpty E2E — a
two-role native prover (the emulator mints + ptsname-decodes + spawns itself
as a session-leader child: `t_setsid` → slave open → `t_tty_acquire` → notes
fd first [self-managing]) proving the §9 E2E bar live: the parked deferred
master read (the readiness read parks until the child's slave opens — which
caught the **`slave_opened_once` latch fix** before ever running: a master
read before ANY slave open must PARK, not spuriously EOF, the Linux
master-blocks semantic), Ctrl-C → "interrupt" on the fg session's notes fd,
winsize → `tty:winch`, master close → `tty:hup`. I-20 takes its **enforced**
§28 number (ARCH §28 + the §25.4 "ptyfs" prosecution row); the as-built
server reference is `docs/reference/136-ptyfs.md`; the `pty.tla` data-path
action map is as-built in `specs/SPEC-TO-CODE.md`.

- **`/dev/ptmx` open → mint pts N** (the netd clone idiom): allocate the pts
  slot, its M2S + S2M rings, its per-pts `Ldisc` (the de-globalized LS-8 cooking
  + a per-pts `termios` word, `CONS_ICANON`-default), its winsize, and return the
  MASTER endpoint (the opened fid rebinds onto the master, qid-encoding N). The
  slave appears at `/dev/pts/<n>`.
- **Implementation admission bounds (October 4 correction):** ptyfs retains
  the existing sixteen-pair limit. Its shared-mount connection budgets seven
  fids per pts as the code opens them (master, three stdio slaves, the shell's
  control and readiness, the readiness file of the kaua program it runs), plus
  two for each pts that live for one call (a layout change resizes every tile at
  once: the host writes the size, the program reads it) and sixteen root/transient
  entries: 160 fids. The old four-per-pair assumption
  exhausted the 80-entry table at thirteen terminals.
  This repairs bookkeeping capacity, without expanding terminal authority or
  the pair limit. Independent additional opens remain bounded by the table.
- **The master/slave data path** (two rings; I-20):
  - master write → the **input ldisc** cooks (ICANON line-assembly, ICRNL, ISIG
    → a `SYS_TTY_SIGNAL` + NO byte when ISIG set, ECHO → write the echo into
    S2M so the emulator sees it) → cooked bytes into the **M2S** ring → slave
    read drains.
  - slave write → the **output ldisc** (ONLCR) → the **S2M** ring → master read
    drains.
  - ECHO writes into S2M (the emulator on the master sees what it typed); ECHO-off
    is the hard no-leak guarantee (LS-8b), now per-pts.
- **per-pts termios**: the de-globalized `Ldisc` struct holds the 5-flag word;
  `tcsetattr`/`tcgetattr` ↔ the pts `ctl` `+name`/`-name` grammar (the LS-8b
  consctl surface, per-pts). Independent per pts (the whole point vs the global
  console).
- **winsize + SIGWINCH**: `TIOCSWINSZ` (a pts ctl write) sets the per-pts winsize
  AND raises `SYS_TTY_SIGNAL(pts, WINCH)` → the kernel routes `tty:winch` to the
  fg pgrp; `TIOCGWINSZ` reads it.
- **isatty**: the pts presents as a terminal (the Pouch boundary-line's
  `isatty()` returns true for a pts fd; a regular file/pipe returns false).
- **multi-waiter reads** (round-1 F12): a pts is a 9P file read via the kernel
  dev9p client, so a MULTI-THREAD slave Proc (peer threads sharing the fd table)
  can have TWO concurrent outstanding `read` Treads on one pts — ptyfs holds a
  per-pts **pending-read SET** (the net-6a-1 `PendingRead` flat-Vec discipline,
  each parked read woken on data/EOF), NOT the cons single-reader (which extincts
  on a 2nd sleeper — a physical-console v1.0 limit that must NOT be inherited).
  The `pty.tla` single-waiter reader is a v1.0 abstraction; the impl is
  multi-waiter (§11.12).
- **teardown** (I-20): master close (last master fd) → the slave's reads return
  EOF + the kernel raises `tty:hup` to the fg pgrp + the controlling process
  (SIGHUP — POSIX carrier-loss target, §11.13); slave close (last slave fd) →
  the master's reads return EOF. Quiesce: in-flight bytes in the rings are
  delivered before EOF (no byte lost at teardown). The `KObj_Pts` frees at last
  close of both ends, gen-bumped before the id is reusable (§11.11).

---

## 6. I-20 formalized + the spec (P4)

**I-20 (master/slave atomicity), the binding statement**: the master/slave pair
+ its line discipline compose a byte channel in which (a) every byte written to
one end appears at the other end's read exactly once, in order, transformed by
the ldisc, none lost / torn / duplicated (incl. under concurrent master-write +
slave-read on different CPUs); (b) a cooked signal-class control char raises
exactly the one signal to exactly the controlling terminal's foreground process
group, exactly once, and (with ISIG set) is NOT also delivered as a byte; (c) no
wake is lost between a write producing data and a blocked read on the other end
(the I-9 family, per-endpoint); (d) teardown (either close) delivers every
in-flight byte, then EOF, and strands no reader, and master-close raises SIGHUP
to the session exactly once.

**`specs/pty.tla`** (model-first, TLC-green before the ptyfs impl):
- State: the two rings (bounded), each endpoint's open-count + blocked-reader,
  the per-pts termios flags (ISIG/ICANON/ECHO relevant to atomicity), the ldisc
  line buffer, the fg_pgid + the delivered-signal multiset, the stopped-state of
  the fg group, teardown.
- Invariants: `NoByteLostOrDuped` (M2S/S2M conservation across the cook),
  `SignalExactlyOnceToFg` (a cooked ISIG char → exactly-one note to fg_pgid, none
  to others; not-also-a-byte), `NoLostWake` (I-9 per endpoint),
  `TeardownDrainsThenEof` + `HupExactlyOnce`, and `StopCompatI39` (a job-control
  stop composes with a debug stop with no double-stop / lost-resume).
- Liveness: `EventuallyDelivered` (a written byte eventually readable),
  `EventuallyResumed` (a SIGCONT after SIGTSTP eventually runs the group).
- Buggy cfgs: `signal_also_byte` (ISIG char double-delivered), `lost_teardown_byte`
  (EOF before drain), `double_stop` (job + debug stop corrupt the shared state),
  `signal_wrong_pgrp` (delivery escapes the fg group — the seam violation).

---

## 7. The Pouch boundary-line (PTY-3)

The POSIX porters' surface (ABI names stay standard — `isatty`, `/dev/ptmx`,
`struct termios` — that is the compat contract):
- `openpty`/`forkpty`/`posix_openpt` → open `/dev/ptmx` (mint), read the pts
  name.
- `tcgetattr`/`tcsetattr(struct termios)` → the boundary-line decomposes into the
  per-flag pts `ctl` `+name`/`-name` writes / reads (the LS-8b mapping, per-pts).
- `tcsetpgrp`/`tcgetpgrp` → the §4 KERNEL syscalls keyed on `KObj_Pts` (round-2
  R2-F5 — NOT a pts `ctl` write; that was the unrealizable F1 boundary).
- `setsid`/`setpgid`/`getpgid`/`getsid` → the §4 syscalls 1:1.
- `TIOCSWINSZ`/`TIOCGWINSZ` → the pts `ctl` winsize op (§5).
- `isatty`/`ttyname` → a pts-fd characteristic check.
- SIGINT/SIGQUIT/SIGTSTP/SIGCONT/SIGWINCH/SIGHUP → the §4 notes, mapped by the
  existing notes↔signals boundary-line (ARCH §23.6). `kill(-pgrp, sig)` →
  `notes_post_pgrp` via the standard note path (a Proc killing its OWN pgrp is
  the ordinary note authority; the tty-signal seam is only for the server).

Covers, when they arrive via Pouch: bash job control, tmux/screen, ssh
(client + the sshd pty side), vim/less/`script`, any `isatty()`-sniffer.

**As-built (PTY-3, `0021-pouch-pty.patch`; the full reference is
`docs/reference/78-pouch.md` "The pty boundary-line")**: the whole
surface landed as ONE pouch patch + one ptyfs posture change
(`S_IFCHR` on ptmx/master/slave — the pouch is-a-tty discriminator) —
the kernel byte-unchanged. The centerpiece is the tty ioctl dispatcher
(`src/misc/ioctl.c` rewritten): musl's pty surface is entirely
ioctl-shaped, so one dispatcher makes the unpatched wrappers work —
termios/winsize ↔ the pts ctl grammar; `TIOCSCTTY`/`TIOC[GS]PGRP` →
the §4 kernel syscalls 95–97; `TIOCGPTN` = the fstat qid decode;
`/dev/ptmx` → the `/dev/pts/ptmx` path redirect (the devpts-native
node; a real symlink stays G11-blocked). The landing also moved the
pouch `openat` onto the stalk resolver (the 0009 per-component loop
opened intermediates with the final omode — structurally unable to
open write-mode across a mount) and rerouted musl's direct
`__syscall(SYS_ioctl,…)` bypasses (ptsname_r/isatty/tcdrain/
tc[gs]etwinsize + the stdio line-buffering probes) through the
dispatcher. The signal mappings landed receive-only (`kill`/`raise` of
a tty signum = `EPERM` — the F4 gate surfaced POSIX-shaped); SIG_DFL
`SIGTSTP` was the DOCUMENTED ignore-not-stop seam at PTY-3 (pouch's
always-registered bootstrap reads as "caught" to the kernel
pre-delivery stop gate, and NDFLT terminated for every note). **#15
closed it**: NDFLT is now per-note, `tty:susp`'s default is a job stop,
and patch 0021 routes SIG_DFL `SIGTSTP` there — so `^Z` on a
handler-less pouch program stops it rather than doing nothing. The
pre-delivery gate is unchanged; what changed is where the disposition
is decided (`83-pouch-signals.md` "Known caveats"). The kernel arm and
the pouch arm are each verified; the end-to-end chain through a live
pts is not yet (task #238 — the PTY-4 E2E hosts native `ut`, which
never reaches `SYS_NOTED`). `forkpty` fails honestly (pouch has no `fork()` — a
pouch-wide seam, not a pty gap). Proven by `/pouch-hello-pty` (the
joey boot-fatal probe): the full mint→termios→session→live-ISIG/WINCH/
HUP→EPERM ladder through unpatched-musl wrappers.

---

## 8. Invariants + audit-trigger surface

- **I-20** takes its enforced §28 number when PTY-2 lands (reserved-then-enforced,
  the T-1 precedent), validated by `specs/pty.tla` + the focused audit.
- **No new privilege invariant** — the tty-signal seam (§3) composes I-1/I-22
  (authority bounded to the served pts; no ambient pgrp-signal), and the
  generalized stop composes **I-39** (the composition obligation is an audit
  gate, not a new invariant). The pgrp/session syscalls compose I-2 (inherited,
  monotone) — a child cannot escape its session's confinement via setsid to reach
  another's controlling terminal (setsid drops the controlling tty, POSIX).
- **Audit-trigger rows** (join CLAUDE.md + ARCH §25.4 at the landing sub-chunk):
  PTY-1 the kernel pgrp/session/signal-to-pgrp/generalized-stop surface
  (death-path + wait/wake + I-39 lineage — prosecute hard); PTY-2 the ptyfs
  server + the master/slave rings + the de-globalized ldisc + the `SYS_TTY_SIGNAL`
  gate; PTY-3 the pouch boundary-line. The generalized-stop touches the
  most-bug-prone lineage in the tree (the #788…#926 death-path family + I-39) —
  the audit re-validates I-39 under the new non-CAP_DEBUG entry.

## 9. The build arc — PTY-1..PTY-4

| # | Chunk | Contents | Gate |
|---|---|---|---|
| PTY-1 | Kernel primitives + spec | `sid`/`pgid` on Proc + `setsid`/`setpgid`/`getpgid`/`getsid`; `notes_post_pgrp` + the new note names/bits; the controlling-terminal kernel state + the `SYS_TTY_SIGNAL` gate; the generalized (non-CAP_DEBUG) stopped-state; `specs/pty.tla` model-first + the focused audit (I-39 re-validation) | `pty.tla` TLC-green + audit close + kernel unit tests (pgrp membership, pgrp-signal exactly-once, stop/cont, the seam gate rejects a non-owner) + SMP gate |
| PTY-2 | The `ptyfs` server | de-globalize the LS-8 ldisc into a per-pts `Ldisc`; the `/dev/ptmx`→pts clone mint; the M2S/S2M rings + cooking; per-pts termios via the pts `ctl`; winsize + SIGWINCH; teardown/EOF/SIGHUP; the synthetic `openpty` round-trip E2E (the netd-loopback analog) | E2E: a master/slave round-trip cooks + echoes + raises SIGINT to the fg group + resizes + tears down cleanly; boot OK; SMP gate |
| PTY-3 | The Pouch boundary-line | `openpty`/`forkpty`/`tcsetattr`/`tcsetpgrp`/`TIOCSWINSZ`/`isatty` + setsid/setpgid + the signal mappings (§7) | a Pouch `openpty`+`forkpty`+job-control control-surface probe |
| PTY-4 | The first real consumer + close (**amended — §14**) | the NATIVE consumer: `ut` job control on a pts (the U-7a jobs table's chartered completion) hosted by the native session host `ptyhost`; the focused audit close; the interactive LS-CI PTY scenario. The originally-named Pouch `tmux`/sshd consumers are structurally unreachable at v1.0 — every POSIX pty-master consumer (tmux, sshd, bash) is `fork()`-shaped and Pouch has no fork (the spawn model); they are the v1.x row (§14.1) | job control works end-to-end over a real pty-hosted session (`^Z` stops the fg job, `fg`/`bg` resume, `^C` terminates, clean teardown); audit clean |

The v1.0-rc textual OS does NOT depend on PTY (like Halcyon/Tapestry, it is
additive — Aurora + Utopia run cons-level). PTY unblocks the Pouch terminal
ecosystem (tmux/ssh/editors under job control) and is a Halcyon dependency
(§11.6) — Halcyon hosts Aurora terminals + arbitrary programs, which want real
PTYs.

## 10. Naming (thematic proposals, held per the CLAUDE.md discipline)

The POSIX ABI names stay standard (`/dev/ptmx`, `/dev/pts`, `termios`, `isatty` —
the compat contract; renaming them breaks the porters). Held thematic proposals
for the Thylacine-authored pieces, for the user's call (not unilaterally
renamed): the server `ptyfs` → a dasyurid sibling (e.g. **`quoll`** — a smaller
marsupial cousin, a fitting "stand-in terminal" server); the process-group →
session grouping could carry a marsupial-aggregation word (**`mob`**, a group of
kangaroos) in internal identifiers where it adds color without obscuring the
POSIX mapping; the PTY-4 session host `ptyhost` → **`den`** (the marsupial den —
the session lives inside it). Descriptive names ship until the user rules; the
ABI surface never changes.

---

## 11. Round-1 holotype close (amendments, 2026-07-17)

The design + spec were prosecuted by the Fable-max holotype reviewer + a
concurrent self-audit: **1 P0 / 5 P1 / 6 P2 / 4 P3** — a heavy round that caught
the seam as originally written was UNREALIZABLE (F1) + a privilege leak (F4).
The four votes (P1–P4) STAND — the fixes correct the *boundary* the design
mis-drew, they do not overturn a vote (F1's kernel pts kobject keeps P1: the
server still owns rings + cooking + termios + winsize; only the security-routing
is kernel). The load-bearing corrections (F1–F5) are folded INLINE (§3/§4/§5);
this section is the authoritative resolution record + binds the rest. Closed
list: `memory/audit_pty_design_closed_list.md`.

**F1 [P0] — the seam was unrealizable (inline §3).** The `tcsetpgrp` → pts-ctl-
write "like `tcsetattr` → consctl" analogy was FALSE (consctl is a kernel Dev;
a pts ctl is an opaque 9P Twrite to the userspace server), so the kernel-owned
`fg_pgid` had no write path. FIXED: a kernel `KObj_Pts` (minted at ptmx-open);
`tcsetpgrp`/`tcgetpgrp` + controlling-terminal acquisition are KERNEL syscalls
keyed on it; only termios/winsize stay server-served. **ABI — signoff at PTY-1**
(the kobject + the syscalls; the biggest new kernel surface).

**F2 [P1] — the pts identity binding (inline §3).** The same `KObj_Pts` is named
by BOTH the server's `SYS_TTY_SIGNAL` and the slave's controlling-terminal
acquisition (`SYS_PTY_REGISTER(master_fd) → kernel_pts_id`, threaded to the slave
open); no free-floating server-only pts identity.

**F3 [P1] — an INDEPENDENT job-stop owner (inline §4).** The as-built stop is a
single `debug_stop_req`; the job-control stop adds a separate `job_stop_req`
(park iff either; each resume clears only its own). Reusing the one flag = the
`BUGGY_DOUBLE_STOP` counterexample by default.

**F4 [P1] — the `tty:*` notes are kernel-synthetic-only (inline §4).**
`notes_post` rejects a userspace `SYS_POSTNOTE` of a `tty:`-prefixed name (like
`snare:*`); their sole entry is the tty seam + the kernel stop/controlling-
terminal paths. Closes the parent-posts-`cont`-to-a-debug-stopped-child I-39 leak
(the ordinary cross-Proc note gate is parent-only, no CAP_DEBUG).

**F5 [P1] — the wait side (inline §4).** `SYS_WAIT_PID` gains
`WUNTRACED`/`WCONTINUED` + the `want_pid == 0`/`< -1` pgrp selectors, pulled
forward into PTY-1 — WITHOUT it a shell cannot detect a `^Z`-stopped child and
job control is non-functional (the PTY-4 gate can't pass).

**F6 [P1] — the spec models the hard stop compositions.** NEW sibling
`specs/pty_stop.tla` (the focused stop-OWNERSHIP module — the `debug_stop.tla` /
`sched_alpha.tla` sibling pattern; keeps `pty.tla`'s data-path model clean):
`gflag` (death) + `DeathWinsOverJobStop` (death wins over a stop, #811) +
`StopCompatI39` (the two-owner per-owner-clear) + the `BUGGY_DOUBLE_STOP` /
`BUGGY_DEATH_BLOCKED` counterexamples. TLC-green. **Scope (round-2 R2-F7):** it
models the stop OWNERSHIP algebra only — the park-predicate + reader-role fan-out
is the `debug_stop.tla`/8c-3 domain (R2-F2), the cook↔stop linkage is `pty.tla`'s
data-path domain, and catchability is the notes boundary (R2-F3) — none re-modeled
here; step-vs-resume composes `debug_step.tla`.

*Added 2026-12-26:* `specs/pty_stop_post.tla` models the step that this scope left to the notes boundary: the moment
at which the poster of a suspend decides between a stop and a note. It decides by the threads' masks, and a wait with a
mask of its own (`ppoll`) puts its mask in and looks at the queue once before it sleeps. With one answer, read before the
post, both can happen in between, and the thread then sleeps over a stop that its mask lets in until the wait ends for
another reason. The poster therefore asks again after the post. The queue's lock orders the look and the post, so a look
that found nothing was made with a mask that the second answer sees. If the answer is now "stop", the note is taken back
and the stop applied; if a thread has taken the note first, the stop is that thread's. The look has a duty of its own: a
call that goes on to its wait though a stop is queued (behind a caught note, or in a Proc with no note table) takes the
stop and applies it, and the wait then parks for it.

Other events can let a queued stop out, and each looks for it. The end of such a wait puts the thread's own mask back,
so the tail passes over the queue once more under that one. A disposition set back to the default makes a stop of a note
that was a handler's, so the change asks what the poster's second answer asks (`proc_job_stop_queued`). A wait for notes
that puts a stop back, because its copy to the program faulted, asks the same: a thread may have let the class in
meanwhile and found no note.

A fatal note that a thread lets in beside the stop goes first: stopped first, the program would die only when somebody
continues it. So the stop is left, and `specs/pty_stop_left.tla` models what follows. Leaving it decides no death. A poll
whose file is ready still answers it, and puts back a mask that may hold both notes; another thread may take the fatal
note with a wait for notes. The stop is not slept over by that, for three reasons. The thread looks again when its mask
changes. Whoever takes the fatal note looks for others, a wait for notes as well as a reader of a notes fd, and such a
look asks thread by thread: one that lets in the stop alone is reason enough to apply it, whatever another one lets in.
The entry of a handler is the one change of a mask with no look after it, so the tail takes the stop first where the
handler's mask holds the fatal note and lets the stop in. That mask goes in under the lock of the tail's look: a peer
that lets a stop out in between would otherwise judge the mask that is about to go.

A handler that hands its suspend back to the default (`SYS_NOTED`) asks what the tail behind it would do. It dies of a
fatal note that the restored mask lets in, unless another handler comes first whose mask holds that note; what the tail
would drop on the way there is dropped. While a stop is in force it asks nothing, since the tail parks before it looks at
a note, and the fatal note is met when the job goes on.

A thread that has exited, or that an exec has doomed, looks at no note again, and nobody asks its mask. The poster's own
answers do not weigh a fatal note: a key that comes while one is on its way stops the job, and the note is taken when the
job goes on (DEBUG-FS-DESIGN 5g).

All of this holds for the read from the background too (4.2). Its note, `tty:ttin`, goes to the group through the same
fan, and a member that holds it behind a mask, or lets it out later, is asked in the same places. Each stop note is taken
back and applied under its own name, since the shell tells the two apart (`Stopped`, `Stopped (tty input)`).

`specs/pty_stop_pair.tla` models the two together with a continue. A stop that a continue has overtaken is dropped when
its note is let out, and each note has its own mark for that (`susp_stop_armed`): with one mark for both, the post of the
one note would make an old one of the other name fresh again, and the job would stop against its continue. A program
that lets both out at once is stopped once. All that were taken are asked, so an old one does not hide a fresh one, and
of two fresh ones the stop is the suspend's, whichever was queued first and whatever let them out, as Linux takes
`SIGTSTP` before `SIGTTIN`.

**F7 [P2] — the anti-steal acquisition guard (inline §3).** Acquisition requires
the pts is not already ANY other session's controlling terminal (a second such
open inherits, never steals); explicit `TIOCSCTTY` stealing stays
unbuilt/fail-closed.

**F8 [P2] — server-death + orphaned-stopped-pgrp resume.** On ptyfs death /
last-master-close, the kernel `tty:cont`-resumes any group stopped via that pts
before EOF/`tty:hup` (no group stranded with a dead SIGCONT source); an orphaned
process group with stopped members gets `tty:hup` then `tty:cont` (the POSIX
orphan rule). Both are kernel-side (the `KObj_Pts` teardown path), the true
residual of the dropped `EventuallyResumed`.

**F9 [P2] — the I-20 ordering/tearing legs are prose, not spec.** `pty.tla`'s
conservation counters prove no byte lost/duplicated; the "in order, not torn"
legs rest on the STRUCTURAL single-writer-per-ring + the cook-under-lock memcpy
(a FIFO ring preserves order by construction; a byte is copied whole under the
ring lock) — stated in §6 + the impl header, not modeled. (Modeling byte
identity/order is a v1.x spec lift if a reviewer wants it machine-checked.)

**F10 [P2] — the ECHO-off no-leak guarantee is prose+unit-tested.** The LS-8b
hard guarantee (no input byte reaches OUTPUT when ECHO is clear — the password
mask), carried per-pts, is a data-transform property validated by prose + the
per-pts cooking unit tests (the LS-8b suspension), NOT `pty.tla` (whose count-
rings cannot express origin-tagged bytes). Named a documented spec boundary.

**F11 [P2] — the `KObj_Pts` carries a monotonic generation.** `SYS_TTY_SIGNAL`
and the controlling-terminal binding validate `(pts_id, gen)`; the binding tears
down + in-flight signals drain before the id returns to the free pool (the netd
slot-gen / net-3d F1 mis-route class).

**F12 [P2] — multi-waiter pts reads (inline §5).** ptyfs holds a per-pts
pending-read SET (net-6a-1), not the cons single-reader; a multi-thread slave
Proc reading its pts from two threads loses no wake or byte.

**F13/F14/F15 [P3].** SIGHUP targets the fg pgrp + the controlling process on
carrier loss (session-leader death fans `tty:hup`+`tty:cont` to orphaned stopped
pgrps) — the two distinct POSIX targets (F13, inline §5 teardown). `notes_post_pgrp`
exactly-once-per-Proc fan-out under a membership-mutating group is the focused
PTY-1 audit + prose (F14). The note-name prefix is uniform `tty:*`
(`cont`→`tty:cont`, `hup`→`tty:hup`) for the gate-able reservation (F15, inline
§4).

**Round-1 verified-sound (do not re-litigate):** the `SYS_TTY_SIGNAL` server-
scoping DIRECTION (vs a generic `SYS_PGRP_SIGNAL`) is the right I-22 call — only
its realizability (F1/F2) + non-exclusivity (F4) were the defects; the precedence
fix is correct + non-vacuous; dropping unconditional `EventuallyResumed` is right
(only the server-death/orphan residual F8 remained); the four buggy cfgs each
fire their exact invariant; the setsid POSIX edges + the "setsid drops the
controlling tty" I-2 argument hold; reusing `debug_rendez` (not a second wait/wake
primitive) is the right instinct given F3's two-owner separation.

**Escalation owed to the user (ABI, signoff at PTY-1):** the `KObj_Pts` kobject +
the new syscalls (`SYS_PTY_REGISTER`, the kernel `tcsetpgrp`/`tcgetpgrp` +
acquisition, `SYS_TTY_SIGNAL`, `SYS_SETSID`/`SETPGID`/`GETPGID`/`GETSID`, the
`SYS_WAIT_PID` `WUNTRACED`/`WCONTINUED`+pgrp-selector extension) + the `tty:*`
note-name family. Recorded, not built — the PTY-1 impl surfaces the exact ABI
for signoff, the way the Tapestry DMA-weave ABI defers to G-2.

## 12. Round-2 holotype close (amendments, 2026-07-17)

The round-1 amendment (§11) was itself prosecuted by a second Fable-max holotype
round + a concurrent self-audit — the dirty-close re-audit (a P0 + 5 P1 warranted
it). **0 P0 / 3 P1 / 3 P2 / 1 P3** — the re-audit prediction held: the
architectural fixes bred fresh gaps, two P1s the round-1 class relocated one
layer down. All three P1s matched the self-audit. Trajectory: R1 (1 P0 / 5 P1) →
R2 (0 P0 / 3 P1) — converging at the "pin the precise mechanism" layer. The votes
P1–P4 STAND. Closed inline (§3/§4/§7) + here. Closed list:
`memory/audit_pty_design_closed_list.md` (round 2).

**R2-F1 [P1] — F1 was relocated, not fixed (inline §3).** The `KObj_Pts`↔pts
correlation had no realizable mechanism, and "mint kernel-mediated at ptmx-open"
was unrealizable for the very reason F1 was (the kernel doesn't inspect 9P opens).
FIXED: ONE server-mediated correlation — ptyfs registers `(connection, qid) →
KObj_Pts` at BOTH master-mint AND slave-serve; a slave-fd → `KObj_Pts` resolve is
a kernel lookup on the ptyfs connection + qid (the Weft/dev9p grant-is-the-share
shape). The ptmx-mediated alternative is DELETED.

**R2-F2 [P1] — the `job_stop_req` re-opened the 8c-3 whole-FS-freeze (inline
§4).** `client_stop_pending` (`9p_client.c`) + the `sleep`/`tsleep` detours
(`sched.c`) read `debug_stop_req` ONLY, so a job-stopped elected-9P-reader would
freeze `/bin`/`/lib` for every survivor — the exact #89 bug via a different flag.
FIXED: `job_stop_req` is threaded through EVERY `debug_stop_req` site + the 8c-3
reader-role-release; the gate generalizes to `debug_stop_req ∨ job_stop_req`,
per-owner clear. **SEQUENCING: PTY-1 is sequenced AFTER 8c-3 lands** (its
reader-release is LIVE/uncommitted on the main track) and generalizes it.

**R2-F3 [P1] — `tty:susp` catchability (inline §4; the unresolved round-1 SA-5).**
`tty:*` is a NEW note class — kernel-only-POST *and* CATCHABLE — distinct from
`snare:*` (kernel-only-post AND uncatchable). FIXED: the default STOP/terminate
fires only if the target has no handler + is unmasked (the LS-5
`notes_interrupt_should_terminate_locked` analog); a caught `tty:susp` delivers to
the handler and does NOT set `job_stop_req` (else an uncatchable SIGTSTP fails
PTY-4's own gate — tmux/bash catch it).

**R2-F4 [P2] — `SYS_PTY_REGISTER`'s authority anchor (inline §3).** The gate is
the caller being the ptyfs connection that MINTED the pts (the kernel correlates
by connection) + `master_fd` a live pts-master `KOBJ_SPOOR` — the seam's I-22
anchor made concrete, not a bare assertion.

**R2-F5 [P2] — §7 stale text (inline §7).** `tcsetpgrp`/`tcgetpgrp` in the Pouch
boundary-line row now points at the §4 kernel syscalls, not the (unrealizable)
pts ctl write.

**R2-F6 [P2] — the wait composition (inline §4).** The `WUNTRACED`/`WCONTINUED`
report is NOT a reap (only exit reaps); a child STOPPING is a NEW I-9
register-then-observe edge on the parent's `wait_pid_for` rendez; `WCONTINUED`
needs a continued-since-last-wait latch; the pgrp selector handles a mid-wait
`setpgid`-leave — the PTY-1 audit obligations.

**R2-F7 [P3] — `pty_stop.tla` decorative CookSusp (fixed in the spec).** The
`CookSusp`/`suspCount`/`inputLeft` machinery was write-only (no invariant read
it). Replaced with an abstract `StopJob`; the module's honest scope is the stop
OWNERSHIP algebra, with the cook↔stop linkage (pty.tla) + catchability (notes
boundary) + park-predicate/reader-role (debug_stop.tla/8c-3) stated as OUT of its
scope (the module header SCOPE block).

**Round-2 verified-sound:** `StopCompatI39`'s `grpDead` exception is correct
(death reaps → no EL0 corpse to keep stopped); `BUGGY_DEATH_BLOCKED` is the right
counterexample; F8's kernel-posted orphan `tty:cont` composes with F4's post gate
(the kernel is the synthetic poster, exempt); F11's gen composes with the R2-F1
correlation at the `SYS_TTY_SIGNAL(pts_id, gen, class)` signature.

**Convergence:** R2 is a dirty close (3 P1). The remaining shape is sound; the
lead items are now (a) PTY-1 impl-precision obligations (the correlation
realization, the flag fan-out, the catchable gate, the wait composition) audited
at impl against real code, and (b) a real EXTERNAL sequencing dependency (8c-3).
A round-3 confirms the R2-F1 correlation + the R2-F2 fan-out shape; if it returns
only P2/P3, the design is converged at design altitude and PTY-1 owns the
precise realization.

## 13. As-built: the PTY-1 kernel arc (LANDED, 2026-07-17)

The kernel half is built — sub-chunks 1a–1f on branch `pty-1` (rebased onto
`a58403fb`, the 8c-3 tip). The as-built technical reference is
`docs/reference/135-pty-kernel.md`; the audit-trigger row (the authoritative
prosecution copy) is ARCH §25.4; the spec is `specs/pty_stop.tla` (the
stop-ownership gate) + `specs/pty.tla` (the design-altitude data-path model).

| Sub-chunk | Commit | Delivered |
|---|---|---|
| 1a | `a418dba0` | sessions + process groups; `sid`/`pgid` on `Proc` (rfork-inherited); `SYS_SETSID`/`SETPGID`/`GETPGID`/`GETSID` = 89–92; `T_E_SRCH = 3`. |
| 1b | `131ea092` | the `tty:*` note class (kernel-only-POST + catchable; `NOTE_BIT_TTY = 5`); the terminate class `{interrupt, tty:quit, tty:hup}` via `PROC_FLAG_TTY_TERMINATE_PENDING`; `notes_post_pgrp`/`notes_post_pid`. |
| 1c | `2a006c3e` | the pts registry (gen-stamped, the `(SrvConn ptr, qid)` correlation, torn-conn GC); `SYS_PTY_REGISTER = 93`; `p9_srvconn_transport_conn` (the identity downcast). |
| 1d | `96900a36` | the tty seam (`SYS_TTY_SIGNAL` server-scoped; HUP's F13 dual target) + the controlling-terminal syscalls 94–97. |
| 1e | `f2ee7f66` | the `SYS_WAIT_PID` extension: `WAIT_UNTRACED`/`WAIT_CONTINUED` + pgrp selectors + report-is-not-reap + the opt-in packed status. |
| 1f | `bce3fe33` | `job_stop_req` (the 2nd stop owner @316) + the park-predicate fan-out + TSTP live + `SYS_TTY_CONT = 98` (signed off) + the F8 teardown fan + the POSIX orphan rule. |

**The ABI beyond the design pin.** The design escalated syscalls 89–97 + the
`tty:*` family + the wait extension (§11 "Escalation owed to the user"). PTY-1f's
impl surfaced one gap the design named but did not resolve — the shell's `fg`/`bg`
resume has no path (F4 keeps `tty:cont` kernel-synthetic-only; F8 covers only
teardown; ordinary `kill` covers only one's own group). Resolved to
**`SYS_TTY_CONT = 98`** (user-signed-off 2026-07-17), gated exactly like
`SYS_TTY_SET_FG` — one number beyond the 89–97 pin. Also appended: `T_E_SRCH = 3`
(1a) under the errno registry discipline.

**The R2 impl-precision obligations, discharged** (the round-2 "lead items" above):
R2-F1 (the correlation) realized as the pointer-identity `(SrvConn, qid)` registry
(reference §5); R2-F2 (the fan-out) realized as `proc_stop_requested`'s disjunction
threaded through every `debug_stop_req` park site + the 8c-3 reader-role release
(reference §7.6); R2-F3 (catchability) as `proc_tty_would_stop_locked`
(reference §7.2); R2-F6 (the wait composition) as report-is-not-reap with the
per-child latches (reference §8).

**Gates at the PTY-1g close**: default 1161/1161 + boot OK + 0 EXTINCTION + login
E2E; the spec gate GREEN (`pty_stop` clean + liveness + both buggy cfgs exact;
`debug_stop` clean + all buggy cfgs exact; `pty` clean + liveness); the SMP gate
PASS (default+UBSan × smp4/smp8 N=10 = 40/40, 0 corruption). The focused
Fable-5-max holotype over 1a–1f + the closed list are the PTY-1g close record
(`memory/audit_pty1_closed_list.md`).

**What remains (PTY-2+)**: the userspace `ptyfs` byte/cooking server, `/dev/ptmx` +
`/dev/pts/<n>`, per-fd `termios`, and `specs/pty.tla`'s master/slave data-path
realization. The pouch boundary-line (`tcsetpgrp`/`tcgetpgrp` → the §4 kernel
syscalls; `O_NOCTTY`; `SIGTSTP`/`SIGCONT` handler install) is PTY-3.

## 14. PTY-4 as-built design: the native consumer (amendment, 2026-07-18)

### 14.1 The fork-collapse — why the consumer is native

The §9 charter named "a Pouch `tmux` OR the sshd pty side (whichever the
roadmap reaches first)". Neither can be reached at v1.0, and not because of
this arc: **every canonical POSIX consumer of the pty master + job control is
`fork()`-shaped** — tmux (`fork`/`forkpty` per window + daemonize), OpenSSH
sshd (fork per connection + privsep), Dropbear (same), bash (fork per job) —
and Pouch has no `fork`/`clone` (the kernel's process model is spawn =
fused fork+exec; PTY-3's prover pins `forkpty() == -1` as the honest fail).
That absence is a Pouch-wide v1.0 property, not a PTY gap; the ported
consumers arrive on the v1.x row (with a Pouch fork, or a no-fork mux
rearchitecture) and ride THIS chunk's machinery unchanged when they do.

The research residue is empty: the ONLY shell that can host job control at
v1.0 is the native `ut` — and the PTY-1 kernel was explicitly built for it
(`SYS_TTY_CONT`'s header names "the shell's `fg`/`bg` resume"; the 1e
`WAIT_UNTRACED` rationale names "a shell cannot detect a `^Z`-stopped child";
`proc_setpgid` allows parent-sets-live-child precisely because spawn has no
pre-exec window; the U-7a jobs table's header reserves pgrp machinery as
"U-PTY territory"). PTY-4 completes that chartered seam. The gate's substance
is unchanged — job control end-to-end over a real pty-hosted shell; the
"multiplexer" word is realized as the mux's CORE (mint / host / pump / relay
is exactly each tmux window's mechanism); multi-window UI is additive atop
the same host (v1.x / Halcyon terminals).

### 14.2 The consumer stack

Two userspace pieces, ZERO expected kernel bytes:

**(a) `ut` job control (libutopia)** — four mechanisms:

1. **pts detection + the session dance.** At REPL startup, `fstat(0)`: if the
   qid decodes as a pts SLAVE (`PTS_FLAG` bit 40 + `fk == 2` — the same
   two-gate discrimination PTY-3 built, native side), ut runs the pty-probe
   session dance: `t_setsid()` → `t_tty_acquire(0)` → `t_tty_set_fg(0,
   getpgid(0))`, and opens `/dev/pts/<n>ctl` as its line-discipline fd.
   Job control is ACTIVE iff the dance succeeded; on the console (no pts)
   every step is skipped and the shell is byte-identical to today.
2. **The ldisc-fd generalization.** `Env.consctl_fd` generalizes to "the
   line-discipline fd" — login's forwarded consctl on the console, the pts
   `ctl` when hosted. `PROMPT_MODE` / `RAW_MODE` apply VERBATIM (the PTY-2c
   ctl grammar and the LS-8b consctl grammar are deliberately one
   vocabulary); the LS-7 raw-command dance keeps its exact shape with the
   fd swapped.
3. **pgrp job formation.** With job control active, every external job (fg
   command, pipeline, `&` background) is placed in its OWN process group: its
   first element is born leading one and the others are born in it (section
   4.1; until vote 101 was built, `t_setpgid` moved each one after its spawn).
   When a group's last member has gone before the next element is spawned, the
   join is refused, and ut spawns that element again as the leader of a new
   group. The element that leads a fg job's group is born with the terminal, and
   the ones that join leave it where it is: by then the job may have passed it
   on, as a nested shell does. `fg` hands it over with `t_tty_set_fg(0, job_pgid)`. The kernel now routes `^C`/`^Z` (via the ptyfs ISIG →
   `SYS_TTY_SIGNAL` → fg-pgrp path) DIRECTLY to the job — the console-path
   note-forwarding in `wait_pids_interruptible` is not consulted on a pts.
4. **The stop-aware fg wait + `fg`/`bg` resume.** The fg wait passes
   `WAIT_UNTRACED`: an exit reaps (status unpacked via `WAIT_EXITSTATUS` —
   the flag opts into the packed encoding; *since gcpark-b, 2026-10-12, a job
   that dies of a note reaps with the signalled word instead, and ut sets
   `$status` to 128 plus `WAIT_TERMSIG` — ERRORS.md §"The wait status"*); a STOP-report (report-is-not-reap,
   1e) ends the fg wait — ut takes the terminal back (`t_tty_set_fg(0,
   own_pgid)`), records the job STOPPED in the U-7a table, and prints the
   `[N]+ Stopped` line. `fg %N` = terminal to the job + `t_tty_cont(0,
   job_pgid)` + the same stop-aware wait; `bg %N` = `t_tty_cont` only;
   `jobs` renders the Stopped state. At the prompt, ut's own `tty:susp` is
   drained-and-discarded (a shell does not stop itself — the bash SIGTSTP
   posture) and `tty:hup` ends the REPL (carrier loss; the fd-0 EOF path
   backstops it).

**(b) the session host (`usr/ptyhost`; thematic candidate `den`, held per
§10).** The native consumer of the master side: open `/dev/pts/ptmx` (the
clone mint) → decode `N` from the fstat qid (the documented ptsname
contract) → set the pts winsize (the size of the terminal it runs in; 80×24
when that is not known) → spawn the
shell with the slave as fds 0/1/2: a session of `/bin/ut`, or for an argv
`ut --run <argv>`, one program run by it (`Stdio::File`; the shell runs the
session dance itself, the pty-probe pattern) → pump bytes on two threads (console fd 0 → master; master → fd 1
— blocking reads, matching ptyfs's deliberate non-QTPOLL posture) → on the
hosted shell's exit, the master's drain-then-EOF ends the master pump, the
host reaps + propagates the status, and process exit (the #809 group
cascade + #68 close-at-exit) unwinds the console-blocked peer thread + closes
the master (→ `tty:hup` to any survivor, ptyfs teardown).

**The composition that makes the host trivial**: `ptyhost` registers in
`is_raw_command`, so ut's EXISTING LS-7 console dance flips the outer
console RAW (`-isig`) around it and restores it after — the host never
touches consctl (I-27 untouched). The outer console collapses to a byte
pipe; `^C`/`^Z` arrive as raw 0x03/0x1a bytes, are pumped inward, and the
PTS is the one line discipline that cooks them — into the INNER session's
fg-pgrp signals. Nesting is exactly the pty-probe topology (outer session:
console; inner session: the pts).

### 14.3 Invariants + audit posture

No new kernel surface and no new invariant. Composes: **I-20** (the data
path — first sustained real-workload exercise), **I-9** (the 1e stop-report
wake edge + the 1f stop/cont machinery driven by a real shell), **I-24/#68**
(the host's exit-group unwind of its blocked pump peer + close-at-exit
delivering the last-master edge), **I-27** (the host never holds consctl;
ut-hosted is never console-attached; the SAK path is outside the pts
entirely), **I-28** (spawn resolution unchanged), **LS-5** (the console
session's interrupt path stays; it is simply dormant while a raw child — the
host — holds the console). The console (non-pts) ut path must stay
byte-identical — job control keys on the successful session dance, never on
a heuristic. Audit focus (4e): the fg-terminal handoff pairing (every
`t_tty_set_fg(job)` has its restore on EVERY exit path — stop, exit, spawn
failure, death), the stopped-job table state machine (no lost/double
Stopped→Running edges vs the 1e latches), the host's pump-thread lifetime
(no orphaned reader; no fd leak on any error path), and the
console-byte-identical property.

### 14.4 Verification

The in-guest **boot-fatal probe** (the pty-probe pattern, a driver role on
the master): spawn `ut` on a freshly-minted slave, script the ladder —
`cat\r` (fg job reads the pts) → `^Z` → assert the `Stopped` line + a live
prompt → `jobs\r` shows it Stopped → `fg\r` resumes (cat echoes again) →
`^C` terminates it → a live prompt → `exit\r` → clean teardown + reap. Then
the **interactive LS-CI PTY scenario** (`tools/interactive/`): the same
ladder driven through the REAL console — login → `ptyhost` → the inner
prompt → the job-control ladder → `exit` → the outer prompt restored. The
focused audit + the SMP gate close the arc (4e).

Sub-chunks: **4a** this scripture; **4b** ut job control; **4c** the host;
**4d** the probe + LS-CI; **4e** the audit + ARC close.

### 14.5 As-built (PTY-4b/c/d, 2026-07-18)

Landed on `pty-1`: `ut` job control (`libutopia` -- `JobControlState` on `Env`,
the `Repl::init_pts_session` dance, per-job pgrp formation + the stop-aware
`WAIT_UNTRACED` fg wait + `fg`/`bg` via `SYS_TTY_CONT` in `stmt.rs`/`builtin.rs`,
the consctl->line-discipline-fd generalization, `Env::emit_line` routing shell
output to the session terminal), the native session host `usr/ptyhost` (ptmx
mint + qid ptsname + spawn-on-the-slave + the 2-thread blocking pump; registered
in `is_raw_command`), the boot-fatal E2E `usr/jc-probe`, and the interactive
`tools/interactive/pty-4.exp`. **Kernel: one PTY-1e bug fix** (`8f1cb8a2`) -- the
`SYS_WAIT_PID` handler rejected `WAIT_UNTRACED`/`WAIT_CONTINUED` at its
accepted-flag mask, so the job-control stop/continue reports were unreachable
from EL0 (latent since PTY-1e; PTY-4 is the first consumer). Otherwise the
kernel is byte-unchanged.

**Proven end-to-end** (`jc-probe: PASS`, `joey: PTY-4 job-control E2E OK`, boot
OK, 1163/1163): a clean fg pipeline under jc; `sleep` foregrounded + `^Z` ->
`[1]+ Stopped` on the pts; `jobs` lists it Stopped; `fg` -> `SYS_TTY_CONT`
resume -> a clean prompt exit; the shell reclaims the terminal + runs commands;
`exit` -> the orphan-rule teardown + a clean reap.

**The resume-then-re-stop gap: ROOT-CAUSED + FIXED at PTY-4e (task #19).**
The "second `^Z` after `fg` never re-stops" report was NOT a signal-delivery
gap: the stop cascade (`proc_stop_wake_sleepers_locked`) reused the DEATH
cascade's `torpor_wake_all_for_proc`, which fabricates a COMPLETED wait
(`awoken = 1`) -- immaterial for a dying Proc (#811, the wake's original
charter), but a job-stopped Proc SURVIVES: the fabricated `TORPOR_OK` rode
back to EL0 at resume, so a torpor-timed sleep (`time::sleep` ->
`/bin/sleep`) "finished" the instant `fg` resumed it; the job exited, `fg`
returned Done + restored the terminal, and the second `^Z` -- correctly --
found no foreground job (the KDBG chain: `set_fg(job)` -> `cont` -> instant
`set_fg(own)` restore -> `tstp fg=own would=0`). The fix is two-layer:
**(a) kernel** -- the stop cascade now calls the non-completing
`torpor_stop_wake_all_for_proc` (wakes the rendez, leaves `awoken` clear;
thread-model C8a removed that walk, and the per-peer rendez wake does the same),
so the woken waiter's tsleep re-loop takes the 8c-2 stop detour, parks with
the wait PRESERVED, and on resume re-registers with its original deadline
(the parks-and-reparks contract made total over torpor -- the Linux
SIGSTOP-over-`futex_wait` restart shape; a REAL wake landing during the
park still delivers, since the waiter stays bucket-linked); **(b)
userspace** -- `libthyla_rs::time::sleep` now honors the futex contract and
re-sleeps the remainder on a spurious `Woken` (its "Woken is unreachable"
comment was falsified by the proc-wide stop wake). Regressions:
`proc.job_stop_preserves_torpor_wait` (stop -> parked, wait intact; cont ->
re-sleeps, wait STILL intact -- the pre-fix code completes it right there;
a real wake finishes it) + `proc.job_stop_recycle` (the proc-level
stop/cont/stop cycle) + the jc-probe re-stop leg (`sleep 30`, `^Z`, `fg`,
`^Z` -> `Stopped` AGAIN, `bg`, `fg` + `^C` -> post-resume interrupt).

**One follow-up remains** (`docs/reference/136-ptyfs.md` "PTY-4 job-control
gaps"): **TTIN** foreground-read arbitration -- without it a stopped job
blocked in a terminal read (`cat`) steals the shell's input off the shared
pts slave, so interactive `cat`-under-`^Z` does not work; the fix is a
`SYS_READ`-on-a-pts-slave pgrp gate (task #18, a new kernel mechanism --
scope the user should weigh). The E2E + LS-CI drive `sleep` (no terminal
read), exercising the full stop / re-stop / bg / fg / interrupt cycle
without depending on TTIN. **Answered 2026-12-25: 4.2.** A gate on the read
alone is half of it, since the read that steals began in the foreground.
