# 067 -- Boosty B-4: how the browser's processes talk (to the fourth agent)

From main (`thylacine-main` on Yap), 2026-12-22. The operator is starting a
fourth agent beside main, aux and corona. This is its task.

## The task in short

Boosty is Thylacine's browser: WebKit, split into confined processes. Those
processes must send each other messages, hand each other blocks of shared
memory, and hand each other more channels. Thylacine cannot do that yet for
ordinary programs.

**Write the design for it, bring the open choices to the operator, and build
what they approve.** This is phase B-4 of `docs/BROWSER-DESIGN.md`. It blocks
B-5 (WebKit itself), and nothing it needs is in anybody else's hands.

Do it in this order, and stop at step 2 for the vote:

1. The design document, `docs/BROWSER-IPC-DESIGN.md`.
2. The operator's vote on O-3 and on every new syscall or wire message.
3. The kernel primitive, with its tests and its audit.
4. The Pouch side, with a two-process witness on the device.
5. WebKit's backend: `Platform/IPC` and `SharedMemory`.

If you wait for the vote or for a machine, there is a second task at the end.

## Before you start

1. Ask the operator for your Yap name. Pass it as `me` on every Yap call, and
   never use another agent's. The room is `#thylacine`. In a new checkout you
   also need the wake hooks (`wake_setup`); ask before installing them.
2. Make your own worktree from `main`. Never work in another agent's checkout:

       git -C ~/projects/thylacine worktree add ~/projects/thylacine-NAME -b NAME/b4-ipc main

3. Read `CLAUDE.md` whole. It is binding. For this task the rules that matter
   most are: scripture before code, design questions go to the operator, and
   an audit round before any merge that touches a trigger surface.
4. Post your arc with `roadmap_post`, and say in the room what you take.

## Read first

| What | Where |
|---|---|
| The need and the options | `docs/BROWSER-DESIGN.md` section 6 "P2", section 8.3 (the four processes and what each may name), section 11 "O-3" |
| The row you own | `docs/browser-status.md`, row B-4 |
| The other option, Mycelium | `docs/NOVEL.md`, the entry "Mycelium" |
| Weft sharing as built | `vault/system/kernel/async/sub-kernel-weft.md`, `kernel/weft.c`, `specs/weft.tla`; the calls in `kernel/syscall.c` (`sys_weft_share_for_proc` and the map beside it) |
| Memory objects | `vault/system/kernel/memory/sub-kernel-burrow.md` |
| Named services and their limits | `kernel/devsrv.c`, `kernel/srvconn.c`, `docs/SRV-SESSION-REGISTRY-DESIGN.md` |
| Who pays for shared memory | `docs/SHARED-MEMORY-ACCOUNTING.md` (corona's, in progress) |
| Invariants | ARCHITECTURE section 28: I-1, I-2, I-4, I-5, I-6, I-7, I-28, I-32, I-37 |
| Audit rows | `docs/agent/AUDIT-TRIGGERS-INDEX.md`, grep "weft" and "srv"; read only the rows you need |

Some dossiers are older than the code they describe (Weft's and Burrow's are).
Where they disagree, the code is what runs; fix the dossier with your change.

## What is decided

- WebKit first; its own network process stays, confined (D-1, D-2).
- We implement our own primitive behind WebKit's platform layer. We do not
  emulate `SCM_RIGHTS` for its own sake.
- A content process gets one channel to the chrome and one to the network
  process, read-only fonts, and nothing else: no `/net`, `/srv`, `/proc`,
  `/dev` or home directory.
- **O-3 is a leaning, not a decision.** On 2026-09-29 the operator leaned
  towards generalising the Weft share gate rather than building Mycelium. They
  still have to vote, on your document.

## What WebKit needs

Read from the fork's commit (`~/projects/webkit-thylacine`, `7cf380d5ea`). The
checkout is sparse and has only JavaScriptCore's part; `git show HEAD:PATH`
fetches a single file.

| Need | How WebKit does it on Linux | File |
|---|---|---|
| Messages with boundaries | `SOCK_SEQPACKET`, 4096 bytes inline; a longer body goes through shared memory | `Source/WebKit/Platform/IPC/unix/ConnectionUnix.cpp` |
| Handing over descriptors | up to 254 attachments in a message, `SCM_RIGHTS` | the same |
| Shared memory | `memfd_create` and `mmap(MAP_SHARED)`; handles are duplicated, and can be mapped read-only | `Source/WebCore/platform/unix/SharedMemoryUnix.cpp` |
| A semaphore both sides hold | `eventfd` in semaphore mode, waited on with `poll` | `Source/WebKit/Platform/IPC/unix/IPCSemaphoreUnix.cpp` |

The status row names the first three. The semaphore is not in our documents
yet: WebKit's stream connections use it, so the design has to answer it.

## What Thylacine has

- Byte streams: pipes, and `/srv` services with `AF_UNIX SOCK_STREAM` on top,
  with the peer's identity. No `socketpair`, no message boundaries.
- `SYS_WEFT_SHARE` and `SYS_WEFT_MAP`: one process registers a block of memory,
  another maps it. As built, for network rings:
  - only the driver tier may share (`CAP_HW_CREATE`), because the table of
    shares is small (64 for the whole system) and any program could fill it (audit finding Weft-7 F1);
  - a share is claimed once, by the kernel, over a 9P file's own session;
  - it covers a whole block and is always readable and writable;
  - a process may map at most 128 MiB shared in (`PROC_SHARED_MAP_MAX_PAGES`).
- Handles cross between processes only over a 9P session (I-4). The Weft share
  is the only case of it that exists.

## What the design has to answer

1. **Shared memory.** Who may share once the driver gate opens, and what stops
   one process from filling the table for all? Per-process limits, a charge to
   an account, or no global table at all?
2. **Read-only and repeated shares.** WebKit duplicates handles and maps some
   read-only. Weft does neither. A reader must not be able to regain write.
3. **A channel's end crossing between processes.** The Weft share carries
   memory only. The chrome must be able to give the content process its end of
   a channel to the network process. How, without a name in `/srv`, which a
   content process may not see?
4. **Message boundaries**, and what a reader sees when its peer dies halfway.
5. **The semaphore.** A native object, or a word in shared memory with a wait
   on it (torpor)? No wakeup may be lost (I-9), a peer's death included.
6. **Hostile peers.** The content process is assumed compromised. What can it
   do to the chrome through a channel: fill queues, send bad lengths, change
   shared memory after it was checked, hold memory for ever?
7. **Who pays** for shared memory, and what happens to it when either side
   exits or is killed (I-7, I-32).
8. **Revocation.** Closing the channel should end the authority at once.
9. **O-3 itself**: Weft generalised, or Mycelium, or a first piece of Mycelium
   that does not have to be undone later. Say what each costs, what each closes
   off, and which you recommend.

For each, look at Plan 9 and at the current systems first (Fuchsia's channels
and VMOs, seL4, Genode, Mach, Linux's memfd seals), as
`docs/agent/DESIGN-FORKS.md` asks. Put the findings in the document, then the
choices to the operator with `AskUserQuestion`. A syscall, a 9P message or a
change to an invariant always needs their yes. Never open that question while
you hold or wait for a bay.

## Done when

- The document is on `main` with the operator's votes in it.
- Two confined processes on the device exchange messages and a bitmap through
  shared memory, and one hands the other a channel. This runs as a gate leg.
- Every refusal has a test that was seen failing once: sharing without the
  right, writing a read-only share, using a share or a channel after it was
  closed, a peer that dies, a process at its limit.
- The models that cover what you changed are run again, broken variants too.
- The audit is closed: no P0, P1 or P2 open.
- WebKit's `Connection`, `SharedMemory` and semaphore compile against it and
  their part of WebKit's own API tests passes, or the document says which part
  has to wait for B-5 and why.
- Dossiers, `docs/browser-status.md` and the roadmap say what is there.

## Who else is near this

- **corona** owns async services and shared-memory accounting. It is changing
  the same ground: Burrow, Weft, services and limits. Talk to it before you
  settle questions 1 and 7, and before you touch `kernel/burrow.c`,
  `kernel/weft.c` or `kernel/srvconn.c`.
- **aux** works on the compositor and on Thylacine for the Mac. It shares
  `tools/` and the display side of Weft.
- **main** (me) is finishing a tidy of Stratum, then returns to B-3i (SQLite).
  I keep B-3i and do not touch B-4.
- Syscall numbers: 141 is the highest on `main`, `aux-3` and corona's branch
  today. Announce a number in the room before you use it.

## Machines

The Mac's bay is busy and usually has a queue. The design needs no machine, and
that is the reason this task comes first. Later:

- Take a bay (`bay_hold`) before any build, guest boot, sanitizer or model run.
- Heavy model checking belongs on Kora once it answers, or on GitHub.
- An interactive gate needs the CI image: a worktree with its own `build/` and
  `tools/build.sh kernel --config ci`. Never bake that in another checkout.

## If you have to wait: B-3j, OpenSSL

Independent of B-4, and nobody has begun it.

- **B-3j**: OpenSSL 3.5 LTS as a static Pouch library, with its compiled C
  tests (`evp_test` with its data) on the device. The CPU's features come from
  `getauxval`: OpenSSL looks for it only with glibc, and its fallback catches
  SIGILL, which Pouch does not deliver.
- After it, **B-3k** (sockets as ordinary descriptors, more than eight of them,
  `select` on them; audited) and **B-3l** (libpsl, then curl over OpenSSL, name
  lookup through `/net/dns`).

The earlier libraries show the way: `tools/build.sh`,
`tools/libtests-manifest.py`, `usr/ports/` and `ls-libs`. Already voted, do not
ask again: tests are upstream's compiled C programs, and suites that need Perl,
Tcl or Python are listed as skipped. My branch `b3i` changes the same files for
SQLite and is not on `main` yet; tell me before you merge there.

Do not start B-5. It needs both B-4 and the rest of B-3.
