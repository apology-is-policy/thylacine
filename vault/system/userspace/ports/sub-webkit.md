---
id: sub-webkit
type: sub
title: "WebKit (Boosty) — JavaScriptCore on Pouch, its Baseline, DFG, FTL, regexp and Wasm BBQ and OMG JITs on one sealed code region, a collector that never suspends a thread, and what the engine asked the platform for"
parent: moc-userspace
code:
  - usr/ports/webkit/README.md
  - usr/ports/webkit/patches/0001-thylacine-jsconly-b0.patch
  - usr/ports/webkit/patches/0002-thylacine-jsc-jit-b2c.patch
  - usr/ports/webkit/patches/0003-thylacine-jsc-gc-park.patch
  - usr/ports/webkit/patches/0004-thylacine-jsc-dfg-b2d.patch
  - usr/ports/webkit/patches/0005-thylacine-jsc-ftl-b2e1.patch
  - usr/ports/webkit/patches/0006-thylacine-jsc-wasm-b2e3.patch
  - usr/ports/webkit/patches/0007-thylacine-wtf-hypha-b4.patch
  - usr/ports/webkit/patches/0008-thylacine-webkit-ipc-b4.patch
  - usr/ports/webkit/patches/0009-thylacine-port-options-b5.patch
  - usr/ports/webkit/patches/0010-thylacine-port-webcore-b5.patch
  - usr/ports/webkit/patches/0011-thylacine-port-webkit-b5.patch
  - usr/ports/webkit/patches/0012-thylacine-pagepaint-b5.patch
  - usr/ports/webkit/patches/0013-thylacine-confined-pages-b6.patch
  - usr/ports/webkit/patches/0014-thylacine-window-b6.patch
  - usr/ports/webkit/patches/0015-thylacine-tabs-b6.patch
  - usr/ports/webkit/patches/0016-thylacine-history-count-b6.patch
  - usr/ports/webkit/patches/0017-thylacine-helper-exit-b6.patch
  - usr/ports/webkit/patches/0018-thylacine-retire-alt-svc-b6.patch
  - usr/ports/webkit/patches/0019-thylacine-connections-b6.patch
  - usr/ports/webkit/patches/0020-thylacine-worker-body-b6.patch
  - usr/ports/webkit/patches/0021-thylacine-streams-b6.patch
  - usr/ports/webkit/patches/0022-thylacine-socket-close-b6.patch
  - usr/ports/webkit/patches/0023-thylacine-worker-download-b6.patch
  - usr/ports/webkit/patches/0024-thylacine-load-flow-b6.patch
  - usr/ports/webkit/patches/0025-thylacine-worker-delivery-b6.patch
  - usr/ports/webkit/patches/0026-thylacine-fetch-byte-pull-b6.patch
  - cmake/Toolchain-aarch64-pouch-cxx.cmake
  - cmake/Platform/Thylacine.cmake
  - usr/ports/webkit/sunspider-run.js
  - usr/lib/thylajit/thyla_jit_thunk.h
  - usr/pouch-hello/pouch-hello-jitthunk.c
  - tools/interactive/ls-jsc.exp
  - tools/interactive/ls-webkit.exp
  - tools/interactive/page-look.py
  - usr/ports/webkit/nogl/mknogl.py
  - usr/ports/webkit/tests/page.html
  - usr/ports/webkit/tests/eats.html
  - usr/ports/webkit/tests/loop.html
  - usr/ports/webkit/tests/reach.html
  - usr/ports/webkit/tests/keep.html
  - usr/ports/webkit/tests/files.html
  - tools/check-webkit-numbers.py
  - tools/webkit-ipc.py
  - tools/webkit-ipc/hypha-linux.cpp
  - tools/webkit-ipc/faults.py
  - tools/webkit-ipc/tests/ipc.cpp
  - tools/webkit-ipc/tests/loop.cpp
audit: hard
guarded-by: [inv-i12]
validated-by: [prose, gate-interactive]
locks: []
hazards: []
abis: []
design: [docs/BROWSER-DESIGN.md, docs/BROWSER-IPC-DESIGN.md]
created: 2026-09-21
updated: 2027-01-01
---
## Purpose

The WebKit port for Boosty, the Thylacine web browser
([[dec-2026-09-21-browser-engine-order]]: WebKit first, then Servo). It is
two programs from one source: `jsc`, JavaScriptCore alone (`PORT=JSCOnly`), and
`boosty`, WebCore and WebKit2 with the window from [[sub-boosty]] (`PORT=Thylacine`, patch 0014).
The stage links `pagepaint` to `boosty`. Under that name the same program paints a page
without a display. Both programs are static, built against Pouch, libc++ and a cross-built
ICU; the engine adds the browser's libraries. B-0 ran `jsc`
with every JIT tier off to measure what a real engine asks of the platform
before any kernel work was designed — the findings list in
`docs/browser-status.md` is its product as much as the binary is. Since B-2c
the Baseline JIT and the regexp (YARR) JIT run, on one `SYS_JIT_CREATE` code
region whose writer is reachable only through a sealed write thunk, and since
B-2d the DFG, since B-2e1 the FTL, and since B-2e3 Wasm's BBQ and OMG: every
tier upstream builds, each held off at run time until its own chunk opened it
([[dec-2026-10-08-jsc-tiers-run-time]]).

Since B-4 the series also carries the first part of the engine above it: how WebKit's
processes talk (patches 0007 and 0008). `jsc` contains 0007, `pagepaint` both.

The source is NOT vendored. WebKit is about 13 GB; it lives in a sparse,
partial clone beside the other forks (`~/projects/webkit-thylacine`, branch
`thylacine`), pinned to `webkitgtk-2.54.6` =
`57bd049a46a7b7259b5c6af5acc9d4ac8322b752`, a release
of upstream's stable line `webkitglib/2.54`. This directory carries the patch
series; `tools/forage.sh webkit` gathers the source and the ICU tarball, and
`CHUNK_WEBKIT=y` (default off) builds and bakes it -- the wiring is described in
[[sub-substrate-build]].

## Contract

- A ~69 MB static `ET_EXEC`, segments R / R+E / RW / RW, no `PT_DYNAMIC`, no
  segment both writable and executable ([[inv-i12]]: the image never is; JIT
  code exists only in the code region below).
- Tiers: the offlineasm LLInt (`ENABLE_C_LOOP=OFF`) and IPInt for
  WebAssembly always; the Baseline JIT, the DFG, the FTL, the YARR JIT and
  Wasm's BBQ and OMG when the process holds `CAP_JIT`. Each was forced off in
  `Options::notifyOptionsChanged` under `OS(THYLACINE)` until its chunk opened
  it; patch 0006 removed the last of that gate (BBQ and OMG).
- Every BBQ and OMG install runs `Wasm::resetInstructionCacheOnAllThreads`
  after it writes the code and before it publishes it, and that function is
  `SYS_ICACHE_SYNC_SPACE` ([[dec-2026-10-13-wasm-space-sync]]): every other
  CPU running a thread of the process takes an interrupt, and a thread not
  running takes an `eret` before it runs. A failed sync is a
  `RELEASE_ASSERT`. The build refuses a `jsc` whose function does not put 128
  in `x8` before an `svc #0`.
- With no fault handler, no tier drops a null check on the strength of a
  fault: `maxAcceptableOffsetForNullReference` answers -1.
- A Wasm module's exit stubs are allocations that may fail: a full pool makes
  the compile a `CompileError` (an instance's wasm-to-wasm stubs: a
  `LinkError`), not a crash.
- A thread that resumes running the VM's code executes an ISB first
  (`MachineThreads::unparkCurrentThread`), so code another CPU patched -- the
  collector with the world stopped, a previous JSLock holder -- is never run
  from stale prefetch. Every Wasm instance executes one before it reads an
  exit stub or runs its start function
  (`JSWebAssemblyInstance::finalizeCreation`), and `Wasm::Module::compileSync`
  before it returns a group. The build refuses a `jsc` in which any of the four
  functions that must hold an `isb` holds none, or in which
  `finalizeCreation`'s comes after its first call into the module record.
- Every thread WTF creates (compilers, collector helpers, the Wasm worklist)
  gets a 1 MiB stack, not musl's 128 KiB default.
- The JIT pool is one 128 MiB code region (64 MiB until B-2e3): its exec alias (RX) is the
  reservation, the writer alias's address lives only as immediates inside an
  execute-only thunk sealed by `SYS_JIT_CREATE_SEALED`, and every write into
  the pool goes through that thunk, which traps (`brk #0xc471`, the Proc dies
  of `snare:brk`) on any write outside the region.
- `jsc` acquires `CAP_JIT` by the SELF form (its own kernel-stamped
  principal) before `JSC::initialize`; `--thylacine-no-cap-jit` skips that,
  and the refused `SYS_JIT_CREATE` (EACCES) leaves the pool empty, so JSC
  runs its interpreters. Any refusal does the same; only EACCES is quiet.
- `USE_SYSTEM_MALLOC=ON`: bmalloc/libpas is out, mallocng is in. Gigacage
  is therefore off.
- `MonotonicTime`, `ContinuousTime` and their approximations are the clock since
  the boot (`SYS_CLOCK_GETTIME` 1), and `numberOfProcessorCores` is the C
  library's `_SC_NPROCESSORS_ONLN`, so the collector's markers and the
  compilers' threads are as many as on Linux. WTF's branches for a system it
  does not know take the wall clock, which stands still for every timer after
  somebody set it back, and one processor. A process that sees no `/ctl/sched`
  counts one still; `WTF_numberOfProcessorCores` in its environment says otherwise.
- A file's modification time (`FileSystem::fileModificationTime`) is the whole second that holds
  it, converted by `file_clock::to_sys` and rounded down. No clock is read for it, so two readings of
  one file agree: a stored Blob is refused when they do not.
- `Thread::suspend` is fatal on Thylacine rather than silently wrong, and
  since gcpark no collector path reaches it: the conservative scan reads the
  stack image a thread parks when it releases heap access (see Mechanism).

- `/webkit/pagepaint [--keep] [--find TEXT] [--agent TEXT] URL OUT.png [WIDTH HEIGHT [SECONDS]]` ends with 0 only when the page
  loaded, its view was told that pixels changed, and the picture was written; with 1 for a page that
  did not load, a page process that ended, or SECONDS gone by; with 2 for wrong arguments.
  `--find` marks every place of TEXT first, and ends with 1 when the page has none.
  `--agent` sends TEXT as the user agent. The port's own names Thylacine, so a test that loads a page of a
  server outside the project gives another one. `--program` starts PATH in the engine's place, for a test's own
  program that has to be born as a page's or the network's process is; no page is painted then.
- The engine is three processes of ONE program. The launcher starts the file that the client named
  (`WKContextConfigurationSetWebProcessPath`; `/webkit/webkit` when it named none) and says the
  role in `argv[0]`: `WebKitWebProcess` or `WebKitNetworkProcess`.
- Only the page's process holds `CAP_JIT`. The browser has corvus make it out to that child by name
  (`thyla_capjit_for_child`, corvus verb 22), and the child takes it (`thyla_capjit_take`) before `InitializeWebKit2`.
- Both native children start confined, with an empty environment and one capability, `CAP_CSPRNG_READ`.
  The kernel intersects the mask passed to `posix_spawnattr_setcaps_np` with the browser's own capabilities.
  The page starts in `/lib/font`, the network process in `/webkit/network`. Each has the channel as descriptor 3 and
  words behind the arguments. Only the page has descriptor 4, the browser's answer about compiling.
  The root descriptor belongs to the parent through the spawn. Neither child gets a directory handle, even later.
  A directory on the same device could reach other mounts retained by the kernel's per-device rule.
- The network's process has no name for a file of its user's. It refuses every `file:` address, and it reads a file for a form or a Blob only
  when the user chose it in a file dialog of that page.
- Neither child holds the browser's terminal. Input is `/dev/null`, and output a pipe that the browser reads.
- The browser reads local pages itself (`LocalFileReader`): regular files only, at most 256 MB each, and only in the one place that a page's process may have
  (`LocalPlace`): beside and below the first local page that the browser had it show. A process that ran a website has none.
- An item of a tab's history belongs to one process. Where a local page is on either side, no other process changes it, shows it, or hears more of it than its number: not even its address.
- What a page keeps that is no website's (session and local storage, databases, caches, locks, channels) is its own process's: it lies in memory under a name that no other process
  can give, and goes with the process. Nothing of it reaches the disk. A channel leads from process to process only between pages of one website.
- A process is heard about its own loads only (`ownNavigation`).
- A number of an item, of a frame in an item, and a name of a Blob are given once. A message that gives one a second time is passed over, or ends its process.
- No message brings lists in lists more than 128 deep (`IPC::Decoder::Level`), and no item of the history a tree of frames deeper than 32 or with more than 1000 of them.
- Nothing that the browser opens or deletes by name lies in a directory of the network's process, but for the one that is emptied (`lib/webkit/tmp`).
- A client that is about to end calls `endEngine` (`EngineProgram.h`): a confined process is killed with its parent at once, and the
  network's has to write first what websites stored. `keepNothing`, called before the first page, leaves no store on the disk.
- Patch 0017 ends the page and network helpers with `WTF::terminateProcess` after the run loop
  and `platformFinalize`. A page that cannot get a network connection takes the same direct exit
  as on IPC loss. The browser and startup failures before the run loop still return normally.
  The curl schedulers can outlive the main loop. OpenSSL's automatic cleanup assumes a single
  thread and frees locks that a worker may still need. The kernel ends the threads together.
  The port relies on explicit cleanup for the following work.
  - On UI disconnect, `NetworkProcess::didClose` waits for local storage sync and storage close on
    every live session. It also waits for earlier session removals. On this port
    `m_didSyncCookiesForClose` means the whole group of callbacks has finished. Finalization
    cancels remaining tasks and removes the sessions without closing a manager twice.
  - Curl's `platformFlushCookies` completes immediately. Removing each network storage session
    destroys its `CookieJarDB`, releases prepared statements and closes SQLite.
  - The storage queue commits local storage before clearing the origin managers. IndexedDB
    immediately closes open databases and aborts unfinished transactions. Both per-origin
    and shared service worker registration stores release their databases on that queue.
    Work still waiting for a timer has no exit-time commit guarantee.
  - Curl's global context is never destroyed. It has no cookie jar file to flush. Patch 0018
    also retires the Alt-Svc cache, which used to save on easy handle cleanup.
  - A helper's stdout and stderr go to a diagnostic pipe. Bytes still buffered in userspace can
    be lost. Files, storage and IPC do not use that pipe for completion. There is no final stdio
    flush, destructor pass or profiler dump on direct exit.
- Patch 0018 leaves Alt-Svc disabled in `CurlContext` and returns no directory for it.
  The port's curl supports neither HTTP/2 nor HTTP/3. When preparing the shared temporary
  directory, the browser with the store lock uses the remaining cleanup time to remove
  `altsvc-cache.txt` and `*.tmp` in `kept/cache/AlternativeServices`. It opens each directory
  without following links, removes only those leaf names in batches of at most 1000 and
  tries to remove the directory if empty. A later start can resume after the deadline.
  Private and lockless launches leave that store alone. Linux coverage is in `keeptest.sh`
  and the `altsvc` and `altsvc-link` cases of `littertest.sh`.
- The engine opens no display. It paints on the CPU, and `WKPagePaint` copies into the caller's pixels.

## Mechanism

**CMake needs a real platform module, not `Generic`.** `CMAKE_SYSTEM_NAME
Generic` loads `Platform/Generic.cmake`, which leaves `UNIX` unset after
the toolchain file runs — so a `set(UNIX 1)` in the toolchain is reset and
WebKit stops at "Unknown OS 'Generic'". `cmake/Platform/Thylacine.cmake`
sets `UNIX`, declares no shared-library support and the `.a` suffixes;
`cmake/Toolchain-aarch64-pouch-cxx.cmake` names the system `Thylacine`,
puts that directory on `CMAKE_MODULE_PATH`, selects the fork clang
(`~/projects/llvm-thylacine/build`, the driver that defines
`__thylacine__`) with the host LLVM's `ar`/`ranlib`/`nm`, points at
`build/sysroot`, takes extra roots (`THYLACINE_EXTRA_ROOTS`, how the ICU
stage is found), links `-static`, and sets
`CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY` so configure probes never
need a runnable link. It maps the source paths as every compiler for the
guest does ([[sub-substrate-build]], `SOURCE_NAMES`). Both files are
port-neutral: any C++ CMake port can use them.

**ICU is cross-built in two passes** (host tools first, then
`--with-cross-build`), static data packaging, `--disable-dyload`. The
target flags go in `CC` itself: with `--target` only in `CFLAGS`, ICU's
dependency-generation steps compile for macOS.

**All of WTF compiled against Pouch unpatched except five files, and all of
JavaScriptCore except two.** The whole delta is one patch, ten files,
+60/−3:

- `PlatformOS.h` — `OS(THYLACINE)` from the compiler's `__thylacine__`.
- `ARM64Assembler.h` `cacheFlush` — `SYS_ICACHE_SYNC` (103) by raw `svc`,
  `RELEASE_ASSERT` on failure. Dead code at B-0; since B-2c it is the publish
  of every JIT write.
- `InlineASM.h` + offlineasm `arm64.rb` — Thylacine takes the ELF branches
  (`HIDE_SYMBOL`, `.L` local labels, the `globaladdr` sequence).
- `MemoryFootprintGeneric.cpp` — upstream bit-rot: it calls `memoryStatus()`
  on platforms that do not declare it. Returns 0 elsewhere.
- `WasmFaultSignalHandler.cpp` + `Options.cpp` — the Wasm fault handler is
  compiled out where there is no machine context, and
  `useWasmFaultSignalHandler` is forced off there; upstream never builds
  Wasm-on with no machine context. `usePollingTraps` is on for Thylacine.
- `OptionsJSCOnly.cmake` — API tests off (the sparse clone has no gtest).
- Three PROBE-ONLY tolerances, each a recorded finding rather than a fix:
  `ThreadingPOSIX.cpp` skips the `SIGUSR1` suspend handler (Pouch's
  `sigaction` admits SIGINT/TERM/PIPE/CHLD only) and makes
  `Thread::suspend` fatal (F7); `OSAllocatorPOSIX.cpp` does not trim the
  slack of an aligned reservation and tolerates the `munmap` failure in
  `releaseDecommitted` (F3). Guard pages and decommit are silently absent
  because WTF ignores those results itself (F4, F5).

**The JIT (B-2c, patch 0002, five files).** `PlatformEnable.h` selects the
separated-WX heap for `OS(THYLACINE)` with no jump islands and a 64 MiB pool
(128 MiB since B-2e3, still one near branch's reach), so one near branch
reaches the whole pool (a `static_assert` proves it).
`ExecutableAllocator.cpp` `createThylacineJITPool` calls `SYS_JIT_CREATE`,
has `thyla_jit_thunk_create` emit and seal the write thunk, scrubs the
returned `thyla_jit_region` with volatile stores, installs the thunk as
`g_jscConfig.jitWriteSeparateHeaps` and adopts the exec alias through
`PageReservation::adoptExecutable` (`PageReservation.h`); commit and decommit
are no-ops there, because the region's pages are demand-zero and charged on
first touch (B-2a). `jsc.cpp` strips `--thylacine-no-cap-jit` from argv and
otherwise calls `thyla_acquire_cap_jit` ([[sub-sdl-port]]; with
`THYLA_CAPJIT_SELF_ONLY` it reports on stderr). `Options.cpp` holds
the run-time tier gate.

**The DFG (B-2d, patch 0004, three files).** `Options.cpp` lets the DFG run.
Baseline is unlinked (its calls and property accesses go through data); the
linked DFG rewrites instructions that run: a direct call linked or unlinked
(`CallLinkInfo`, `DirectCallLinkInfo`), a discarded function's invalidation
points replaced by jumps (`JumpReplacement::fire`), an OSR exit's jump pointed
at its lazily compiled ramp (`repatchJump`), an arithmetic IC's inline code
(`JITMathIC`), and, before the function is installed, a constant
(`LazyJSValue::emit`'s main-thread finalization task). Each goes through
`performJITMemcpy` and the thunk and is followed by `cacheFlush`. Baseline's
arithmetic ICs (`JITMathIC::generateOutOfLine`) rewrite a finished Baseline
function too, once each, on the JS thread. Three kinds
of thread write code: the JS thread (its `svc` returns through `eret`, which
synchronizes its own CPU), a `JITWorklist` thread (the JS thread installs its
code after `crossModifyingCodeFence`), and the collector, which discards and
unlinks code in its end phase with the world stopped -- and JavaScriptCore
stops the world only when no thread holds heap access (an access holder is
handed the collection and runs it on its own CPU). `SYS_ICACHE_SYNC`'s ISB
synchronizes only the CPU that called it, and heap access is retaken by a
compare-and-swap with no syscall, so `MachineThreads::unparkCurrentThread`
runs `WTF::crossModifyingCodeFence()` first: gcpark made it the one point every
resume passes through (both `acquireAccess` arms, and a JSLock entered on
access another thread holds), and it also covers a JSLock handed to a thread
on another CPU after its previous holder patched. HotSpot's
`cross_modify_fence` at safepoint exit is the precedent. `build_jsc`
disassembles the symbol-bearing `jsc` and refuses the build when that function
holds no `isb` (after checking it disassembled at least eight instructions),
because no run can show the fence missing. A branch out of its 26-bit range
stops the process: upstream's `unconditionalBranchImmediate`, which every such
branch goes through (`linkJumpOrCall`, `replaceWithJump`, `fillNearTailCall`),
has a `RELEASE_ASSERT` on the offset. The pool's
`static_assert` puts every branch inside the pool in range; the check catches
a target outside it. The DFG emits ARMv8.0 code only: Pouch compiles for
`armv8-a`, and `collectCPUFeatures` has no Thylacine arm, so LSE atomics,
`FJCVTZS`, FP16 and `FRINT` read their compile-time default, off.

**The FTL and the Wasm plan fence (B-2e1, patch 0005, four files).**
`Options.cpp` lets the FTL run; BBQ and OMG stay off. The FTL adds one kind of
rewrite to the DFG's: its property caches are code, not data (upstream forces
`useHandlerICInFTL` off), so `linkCodeInline` rewrites an access's whole
inline region in place, or `replaceWithJump` points it at a stub. A rewrite of
more than one instruction runs only on the JS thread, which is never inside
the region it rewrites (the slow-path call that triggers it sits outside);
the collector's resets are single instructions written with the world
stopped. Everything else the FTL patches -- OSR-exit jumps, lazy slow paths,
invalidation points, direct calls, arithmetic caches -- is a DFG kind made by
the same three kinds of thread, so B-2d's three rules cover it, and the FTL's
`JITFinalizer::finalize` runs `crossModifyingCodeFence` before it installs a
compiler thread's code, as the DFG's does. The FTL polls for traps
(`CheckTraps` lowers to a load and a lazy slow path), so a runaway FTL loop is
interruptible like a DFG one.

A Wasm module's exit stubs are JIT code written off the JS thread. Its
wasm-to-JS stubs come from the *validation* plan: `Module::Module` takes them
from the `IPIntPlan` of `Module::validateSync` or `validateAsync`, and the first
worklist thread to claim them generates them in `EntryPlan::compileFunctions`.
A CalleeGroup's wasm-to-wasm stubs are written by the thread that completes its
plan; the IPInt group completes on the thread that creates it
(`completeSyncIfPossible`), and another thread may take that group later. A
wait that finds a plan done (`Plan::waitForCompletion`) returns without
sleeping, so a JS thread could run stubs another CPU wrote with no
context-synchronization event between. Upstream has the same gap.
`JSWebAssemblyInstance::finalizeCreation`, which both instance-creation sites
call before any stub is read or the start function runs, and
`Wasm::Module::compileSync`, which returns a group, now run
`WTF::crossModifyingCodeFence()` first ([[dec-2026-10-13-wasm-plan-isb-writers]]); the
first is the one every consumer passes. `build_jsc`'s ISB check became a list
of four functions: `unparkCurrentThread` (patch 0004), the two plan consumers
(0005) and `FTL::JITFinalizer::finalize` (upstream's fence, asked for so that a
merge cannot drop it), and for `finalizeCreation` the `isb` must also come
before its first call into `WebAssemblyModuleRecord` (`initializeExports`, then
`evaluate`, which runs the start function): a fence moved below that call would
still be present. The B-2d `jsc` holds no `isb` in either plan consumer, so the
check can fail; the position test refuses a marker call laid out before the
`isb` and a call that is not there (run on the device `jsc`, 2026-10-13).

`WTF::stackSize()` gives every thread WTF creates 1 MiB on a libc that is
neither glibc nor bionic, because musl's default stack is 128 KiB; the arm
named only `OS(LINUX)`, so on Thylacine the compiler, collector and worklist
threads ran on 128 KiB (jsc's `PT_GNU_STACK` is empty, which leaves musl's
`__default_stacksize` alone), the same size as JSC's own soft reserved zone.
Patch 0005 adds `OS(THYLACINE)` to the arm.

**Wasm's BBQ and OMG (B-2e3, patch 0006, six files).** `Options.cpp` no
longer forces them off. Their code is written by a Wasm worklist thread (or
by the JS thread, for a plan it waits on) and reached by threads that pass no
fence of their own: a call into a BBQ or OMG function is a near `bl` that
`CalleeGroup::installOptimizedCallee` retargets in each caller
(`updateCallsitesToCallUs`), and an OMG loop entry is a callee
`OSREntryPlan` publishes for a running BBQ loop to jump into; the rest is
data. Upstream suspends every thread that ever entered a VM so that each
takes a context-synchronization event at its signal handler's return. Both
installers call `resetInstructionCacheOnAllThreads` after the new code is
written (its own outgoing calls linked) and before anything lets another
thread reach it -- the indirect-call entrypoint store and the callers'
retargeted calls, or the OSR-entry callee's publication -- under the
CalleeGroup's lock; patch 0006 makes it `SYS_ICACHE_SYNC_SPACE` (B-2e2,
[[sub-kernel-sched]]), whose wait depends on no userspace lock, only on other
CPUs taking an interrupt. The thread set upstream walked is no longer tracked.
`build_jsc` disassembles the function and requires that the last write to
`x8` before an `svc #0` put 128 there; the B-2e1 `jsc` (the thread walk, 90
instructions) fails it.

The pool rises to 128 MiB ([[dec-2026-10-13-jit-region-128]]), the kernel's
`JIT_REGION_MAX` since B-2e2 and exactly `nearJumpRange`, so the pool-size
`static_assert` still proves every branch in range without jump islands.

`maxAcceptableOffsetForNullReference` answered 0 with the fault handler off,
and BBQ's `emitRefTestOrCast` and B3's ref.cast lowering compare
`offset <= answer` without asking whether the handler is on (the other two
callers do ask). A `ref.cast` of a nullable reference to a non-null struct or
array type therefore dropped its null check and loaded the structure ID, at
offset 0, from null; the macOS `jsc` with `--useWasmFaultSignalHandler=false`
dies of SIGSEGV there under BBQ and under OMG and throws under IPInt. The
answer is now -1 wherever no offset is safe (no handler, no unmapped room
above null, off ADDRESS64), so every caller keeps its check and none changes.

`wasmToWasm` (`WasmBinding.cpp`) and `wasmToJS` (`WasmToJS.cpp`) asked the
pool `JITCompilationMustSucceed` and then tested `didFailToAllocate`, which
cannot fire: a full pool crashed the process where `EntryPlan` meant a
`CompileError` ("Out of executable memory at stub generation"). They ask
`JITCompilationCanFail`, so a stub fails at the pool's 25% reserve: a
wasm-to-JS stub (the module's validation plan) fails the compile with a
`CompileError`, a wasm-to-wasm stub (an instance's group) the instantiation
with a `LinkError`. The builtin trampoline keeps MustSucceed; it is reached
only under `JIT_CAGE`, which this port does not build. The `Wasm::Thunks`
(each generated by the first BBQ or OMG compile that needs it) and the
JSToWasm shared thunk also stay MustSucceed, as upstream's reserve intends: a
pool already full past the reserve at the first tier-up crashes there.

**The write thunk** is 33 hand-encoded A64 words from
`usr/lib/thylajit/thyla_jit_thunk.h`, never assembled at run time, so no
LinkBuffer ever holds a readable copy of the writer address. `write(offset,
src, n)`: `brk` if `offset > size` or `n > size - offset`, both unsigned (a
negative offset is a huge one); an 8-byte write at an 8-aligned destination
is one 64-bit store, so an Atomic repatch stays one store; otherwise 32-bit
stores, then a byte tail; `x3`, the register that held the writer address,
is zeroed before `ret`. The same header builds
`usr/pouch-hello/pouch-hello-jitthunk.c`, the witness: JSC never writes out
of range, so only a probe reaches the bounds. In bounds it writes at the
region's edges through the thunk (each store path, and a zero-length write at
the end) and reads every byte back through the exec alias; with an argument
it makes one out-of-bounds call (`1@end`, `5@end-4`, `8@-8`, `size+1@0`), one
process each because a Proc holding a live code region cannot fork (B-2a F3;
`jsc` itself never forks: no fork or spawn in JSC, WTF or bmalloc).

**The device gate.** `tools/interactive/ls-jsc.exp` runs six legs as the logged-in user, each of
which is the measured symptom of something: `hello` (exec + the LLInt),
`icu` (`1.234.567,891` through the static ICU data), `recurse` (a graceful
`RangeError` -- needs true main-thread stack bounds, pouch 0033), `heap`
(400,000 object pushes -- needs a true RAM figure, pouch 0034), `typed` (a
64 MiB typed array written at its last byte), `wasm` (the object exists and
validates a header, IPInt). B-2c adds the JIT legs, each paired with its
denied twin one flag away (a "false" or a "Can't JIT" alone is also what a JIT
that never started prints): `jit`/`jit-deny` (`$vm.baselineJITTrue()` in a
hot function), `rx`/`rx-deny` (a pattern through the YARR JIT; denied, JSC
says "Can't JIT"), `loop`/`loop-deny` (the same int32 sum both ways),
`sunspider`/`sunspider-deny` (SunSpider 1.0.2, three runs; 23 of its 26
tests check their own result), `tiers` (every tier asked for by flag; Baseline
and DFG on), and `thunk`/`thunk-oob` (the probe above; each out-of-bounds call must
die of `snare:brk`, read from the kernel's `user fault:` console line, and
`snare:segv` would mean the store ran outside the region). Every marker is printed in lower case by the
guest and asserted in UPPER case through `tr`, and no expected string occurs
in the typed line (inputs are spelled `6*7`, `4e5`, `64<<20`): the terminal
echoes what is typed, and an expect the echo can satisfy proves nothing.
`$errstr` is never consulted; `ut` does not clear it after a success.

B-2d adds the DFG legs, each with a twin one flag away. `dfg`: a hot
function reaches DFG code (`$vm.dfgTrue()` folds to true only there);
`dfg-off` (`--useDFGJIT=false`) stops at Baseline, `dfg-deny` reaches
neither, `dfg-sync` (`--useConcurrentJIT=false`) compiles on the JS thread
and gets there too. `osr`: a DFG function speculating int32 gets a double
and a string -- two OSR exits through the one ramp compiled on the first,
its jump patched -- and both answers are right (the leg calls on until the
worker's compile has landed); `numberOfDFGCompiles` reads 1000000
whenever the DFG is off, so the leg asks for at least 1 and fewer than that.
`watch`: a DFG loop reading an array hole calls out to code that puts an
indexed getter on `Array.prototype`; the watchpoint discards the running
loop's code, the patched invalidation point sends it to Baseline, and the hole
reads 42 (a broken discard reads `undefined`); the call passes
`$vm.dfgTrue()`, so the leg also shows the loop was DFG code when the
watchpoint fired. `gc-jettison`/`gc-jettison-ctl`: twenty rounds each make
a fresh function DFG code that calls a fresh closure, which the DFG folds in
as a constant -- a weak reference of the DFG block. The closure is dropped
(the function kept) and jsc parks in `flashHeapAccess` under the continuous
collector; a DFG block whose weak reference died is unmarked, and the
collector's end phase discards it (`JettisonDueToWeakReference`), firing its
invalidation points and unlinking its callers. `$vm.codeBlockFor` reads the
function's tier without calling it, so DFG gone back to Baseline with no call
in between is a collector discard. The leg needs every round to reach DFG
code, every call right and at least one discard; its twin keeps each closure
alive and must see none (on the macOS `jsc`: 10-13 of 20 against 0; with the
DFG off no round reaches DFG code). The first version counted "due to
JettisonDueToOldAge" log lines, which JSC gives only an LLInt or Baseline
block: it passed with the DFG off (Fable r1 F1). Which thread conducted each end phase is not
observable. `loop-baseline` and `sunspider-baseline` record the DFG-off times
beside the all-on ones.

B-2e1 adds the FTL legs, the DFG's again: `ftl` (`$vm.ftlTrue()` folds to true
only in FTL code, and is false in DFG code, so it is never vacuous), `ftl-off`
(`--useFTLJIT=false` stops at the DFG), `ftl-deny`, `ftl-sync`. `ftl-osr`: an
FTL function speculating int32 takes a double and then a string, two exits
through one exit, and `--verboseFTLOSRExit` must log exactly one exit-stub
compile: the second exit took the jump the first patched. The tier probes
match the JIT-type word in `$vm.codeBlockFor`'s dump (`, FTLFunction`), since
the dump also prints `(FTLFail)` and `(HadFTLReplacement)` for other tiers.
`ftl-ic`: an FTL property cache meets four new shapes, one a getter, 1000
times each, and must stay in the same FTL code block (a call that left FTL
code would add 1000); with the FTL off it reads red. It cannot see a rewrite
that does nothing: with `replaceWithJump` gone from
`rewireStubAsJumpInAccess` and `linkCodeInline` refusing, it still passes,
since every access then takes the slow path, which answers right and returns
into the same code. It shows that the rewrites run without breaking the code;
`ftl-osr` is the discriminating patch witness. `wasm-sync` and
`wasm-async`: a module whose export calls a JS import, compiled each way, runs
its exit stubs 1001 times. `stack`: a runaway recursion on a `$.agent` thread
(a WTF thread like the compilers) must reach more than 131072/48 calls; an
LLInt frame is at least 48 bytes, so no 128 KiB stack holds that many
(`--useJIT=false` keeps one call per frame). `loop-dfg` and `sunspider-dfg`
record the FTL-off times; `gc-jettison` pins `--useFTLJIT=false`, because
its probe reads a DFG tier.

B-2e3 adds the Wasm tier legs, on hand-encoded modules (the host has no
`wat2wasm`; each module was validated, and each leg's exact command run, on
the macOS `jsc` first). A function reads its own tier as
`10*callerIsBBQOrOMGCompiled() + $vm.omgTrue()`, both imports looking at the
calling Wasm frame: 0 interpreted, 10 BBQ, 11 OMG. `wasm-tier` calls one until
it reads 11; `-bbq` (`--useOMGJIT=false`) stops at 10, `-ipint`
(`--useBBQJIT=false`) and `-deny` stay at 0. `wasm-patch`: `a(x)` calls `c()`
(when x is 1) through the near call BBQ links at a's install; `a(0)` runs until
a runs BBQ code, so c is still interpreted, then c alone is called until it
runs OMG code, and `a(1)` reads 11 only if c's installs retargeted a's call
(left alone it lands in c's interpreted code and reads 10).
`wasm-osr` and its `-bbq` and `-ipint` twins: one call of a 1e8-iteration
loop that then reads its own tier, so a call that starts interpreted and ends
in OMG (or BBQ) code entered it by loop OSR; each prints its time, the
benchmark. `refcast-bbq`, `-omg`, `-ipint`: a null `ref.cast` to a struct type
after the function reached each tier must throw a `RuntimeError`.
`wasm-canfail`: with `--useExecutableAllocationFuzz=true
--fireExecutableAllocationFuzzAtOrAfter=1` every CanFail allocation fails, and
a module with imports must be a `CompileError` naming the stubs, compiled
synchronously and by `WebAssembly.compile`; its twin without the fuzzer
compiles both ways. The macOS `jsc` (MustSucceed stubs) compiles under the
fuzzer, the behaviour the leg refuses. `wasm-canfail-group` covers the other
kind: one run counts the CanFail allocations a module costs (the verbose
fuzzer prints the count at exit), a second lets exactly those succeed, and
the instance's group must fail its first wasm-to-wasm stub with a
`LinkError`. Every Wasm leg, `wasm-sync` and `wasm-async` included, now needs
exit status 0 as well as its reading: with upstream's thread walk restored,
those two printed their readings and then died of `snare:abort` at a
background BBQ install, and passed. `tiers` reads every tier on.

**The run loop waits on descriptors (B-4, patch 0007, eight files in WTF).** WebKit's
JSCOnly port has a run loop that sleeps on a condition and cannot see a file. A
`DescriptorMonitor` (`wtf/generic/DescriptorMonitor.h`, GLib's `GSocketMonitor` in its
place) registers a descriptor with one loop. A loop with no monitor sleeps as before,
which is every loop `jsc` has. One with a monitor calls `poll` over them and over a pipe
of its own; a thread that changes the loop's state writes one byte there, under the
loop's lock and only while the loop polls. Readiness is a level: the callback runs on each
turn until it has read, or stopped the monitor. A nested loop leaves out the source whose
callback started it. `wtf/thylacine/HyphaCalls.{h,cpp}` holds the native calls that Pouch
has no function for: make a hypha with a chosen queue, offer, claim, drop, and duplicate
with fewer rights. The loop keeps its timers in WTF's `RedBlackTree`, whose `remove()`
resets the removed node (upstream's since 2.54.6): with checked pointers left to its former children, a timer
that had fired and outlived the next one would end the process, `jsc` too.
A loop takes 63 monitors at most (`maxDescriptorSources`), which with the wake pipe is a `poll()` of 64
entries. The kernel takes more, but keeps only 64 without asking for memory, and the loop has no answer to
`ENOMEM`: it would spin and call nobody. A connection's own loop has two. `tools/check-webkit-numbers.py`
compares the number with `POLL_FEW_NFDS`. For the optional account monitors, patch 0015 adds
`DescriptorMonitor::tryStart`. On the loop thread it declines when fewer than 16 of the 63 slots
are free or the wake pipe cannot be opened. Mandatory sources still use `start` with its assertion.

**WebKit's messages over hyphae (B-4, patch 0008, seventeen files).**
`ConnectionThylacine.cpp` stands where `ConnectionUnix.cpp` stands elsewhere.
One IPC message is one or more messages of a hypha. Each has a 24-byte header; the first has a
byte of rights for each attachment and as much of the body as fits in the block size of the
end (32 KiB), the others have the rest. No body goes in shared memory, where it would count against
the sender until a peer takes it. The files are offered first, the first header carries the offer's
number, and the receiver claims them when the whole message is there. A connection reads and writes
without waiting, on its own queue. When it is invalidated it sends what it was given before; one that
has offered files, or whose end a message still holds that nobody has received, then says that it is
closing and keeps its end until the other side is
closed, because its offers end with it. That lasts ten seconds at most, and for 32 connections of a
process at once. An end that this side decides on (`EndedBy::ThisSide`: a broken rule, a lost message, a
limit) closes the descriptor at once, under `End::lock`, whoever still has files to claim from it. A message that cannot be sent, or whose files
cannot be claimed, ends the connection, so a receiver can see a stream stop early and
never one with a gap.

Files wait at the cost of the side that is trusted less. Every decoder has an `AttachmentSource`, which
here is `WaitingFiles`. The client side of a connection claims through it when it has read the message
(`takeAhead`), for the whole process at most 256 files and 32 MiB that nobody has received, and goes on if
there is no room, so that a reply behind them finds some. The side that made the connection (`m_isServer`) claims when a thread receives
the message, and so does the client then:

- `Connection::mayReceive`, on a thread that waits or belongs to a work queue, sleeps between attempts, for
  one second, or ten while another thread is not done with a message that has files (`handlingThreads`).
- The dispatcher does not sleep. Each function of a connection that comes there has a `Turn`: a message, the
  messages of `SyncMessageState`, or the close. When the first message of a turn finds no room, the turn waits
  in `m_waitingTurns`, and so do all that come after it (`isTurn`), in their order. `takeNextTurn` comes again
  after 4 ms, and takes one turn at a time once there is room. What is left of a turn for many messages goes
  back to the front (`isIncomingMessageWaitingForRoom`, `putBack`). With throttling one turn is for all
  ordinary messages, so it waits there once.
- A reply whose handler was given a dispatcher goes there past the message queues. `putOffReply` puts it behind
  the turns that wait when that dispatcher is the connection's own (`Turn::Reply`, `m_waitingReplies`: a number and the
  function that delivers it). On any other it is delivered at once: upstream keeps no order between two threads.
  After a message was lost the handler is told that there is no reply. `invalidate()` posts the functions of those that
  wait, without their messages (`cancelWaitingReplies`).
- So for a promise with a dispatcher. `NativePromise` (0007) has a `DeliveryGate`, which `settleWithFunction` takes and
  which is asked once on the target's queue, unless the promise is disconnected; it may keep the delivery, which looks at
  `m_disconnected` again when it runs. The connection puts the delivery into a `MessageScope` (`putOffPromisedReply`), so the
  function that gets the value can refuse it.
  The gate goes along when a promise is passed on to another of its type. One that is turned into another type names no
  queue, and is settled on the connection's, where `mayReceive` does not sleep: without room it ends the connection.
- A message that a thread has waited for by its name, such a reply, and a reply to a handler with a dispatcher go
  through `handleMessage`, which ends the connection when they are refused or cannot be decoded. `sendSync` does the same
  for its reply. A stream decodes the reply to its own synchronous message by itself and tells nobody of one that it
  cannot decode.
- Every road asks `mayReceive` before it decodes, `sendSync` and both sides of a stream too (`StreamClientConnection::sendSync`,
  `StreamServerConnection::processOutOfStreamMessage`): a file that is gone is the end of the connection and no invalid
  message, of which the client would be told.
- `MessageScope` says for each thread which message `markCurrentlyDispatchedMessageAsInvalid` means, since a handler may
  run the loop that brings the next one (`m_threadsOfReceivers`).

What is on its way to a queue of its receiver's, or of its reply's handler, stays in the connection (`KeptMessage`,
`m_messagesForReceivers`), and the function in that queue has only its number. So it goes with `cutOff()`, and with an
`invalidate()` by this side (`dropMessagesForReceivers`), whatever the queue does, and none is kept that is being read
at the time. It also goes with that function, for a promise that nobody asks. After a close by the peer the messages for
receivers stay, count, and are received; if this side then invalidates the connection and drops
messages, a reply for the same thread goes with them (`m_droppedMessagesOn`).

`dispatchDidCloseAndInvalidate` goes behind every message that is still there, with throttling too.
`Pause::isShortForTooLong` adds up attempts, each for 32 ms at most, so a busy thread uses up nobody's ten
seconds. `WaitingFiles` holds the end (`Connection::End`) by reference, and its destructor drops an offer
that nobody received.

`m_unreceived` counts the bytes that have arrived and not been received, with those of an unfinished
message, 1 KiB for each message and the room for attachments; the share of a message goes with its decoder.
`m_unsent` counts what this side was given to send, by pages and with 256 KiB for each file, and `m_unsentInFiles` the
files' sizes; an encoder's share goes with the encoder (`CountedBytes`, for all of them). At 16 MiB of what came or of what
waits to be sent the side that made the connection stops reading (`mayRead`), unless a thread of its
dispatcher waits (`SyncMessageState::isWaiting`) or the peer has closed. At each further MiB of any connection
`isRoomLeftInAll` takes the sum, without connections that were cut off. Past 256 MiB the connection waits, except for the oldest unfinished message
while less than 16 MiB of all is complete. `cutOff()` ends one that is still unfinished after ten seconds of reading, or the largest
if the thread waits, and frees its messages from its own queue, without the dispatcher. What an invalidated connection has still to send
stays then (`Unsent::Stays`), also when a claim was lost; it goes when the peer sent what was refused, or for the limits that follow (`Unsent::Goes`, `m_dropsUnsent`). What waits to be sent
has two limits over all (`limitUnsent`, which ends one connection after another until they hold), asked where a connection's own sum passes another 256 KiB (so with every file), and every ten seconds while an output is
pending (`m_unsentLimitTimer`, which stops with the descriptor: a delayed function would keep the queue's thread). `m_lastTaken` is when the peer
last took something: a write that succeeded, or the first message after an empty queue, set before its bytes; it means nothing before
`m_isOtherSideThere`, the first thing that the peer sent, or took out of a full queue. Past 64 MiB, with the files' sizes, of those that have taken nothing for ten seconds the one of
them ends that holds the most. Past 512 MiB of all, without those sizes, the one ends that has had more than 16 MiB for the longest time (`m_fullSince`), or the
one that holds the most when none has: a peer that takes a little now and then does not get out of that. One that is not open yet does not count. `maySend` refuses a message of more than 128 MiB or 254 attachments in
the call that sends it; a reply of that size ends the connection.

In `Connection.cpp` the patch mends five faults of upstream's. An ordinary message with the flag "receive
while waiting for a reply" made the receiver take a lock that it held; here it also ends the connection, since
each such message would leave a function behind, and so does one that its receiver refuses,
on a queue of its own too (upstream only marks the dispatcher's message). In the second case
nobody receives what comes after it (`endAfterRefusedMessage`, `cutOff`). `flushSentMessages` did not wait for the message that is being
sent. A connection that a message's
handler invalidated was used through a null pointer when the reply was there too. Messages that nobody
would receive any more stayed after an invalidation; the messages before a reply are now found by order, not by
the last one of them, which may be gone. A connection whose `open()` failed still
called itself valid. `IPCSemaphoreThylacine.cpp` is a hypha with the smallest queue, a
signal one byte; the side that made it keeps both ends and signals both ways.
`SharedMemoryUnix.cpp` makes a read-only handle by taking the write right off, which
upstream's Unix ports leave open (their bug 131542).

**The port (B-5, patches 0009 to 0012).** `PORT=Thylacine` starts from upstream's PlayStation
port, the one that hands its picture to its caller and needs no toolkit. 0009 holds the options and WTF's
list of files, 0010 WebCore, 0011 WebKit2, 0012 `pagepaint`. The files of PlayStation's that are empty
answers, or that know of no display, are named in the port's lists (accessibility, screen, network notices, MIME
types, the view, the page client, preferences); what is Sony's or libwpe's has a file of this port's
under `thylacine/`.

- *Painting.* Accelerated compositing is off (`WebPreferencesPlayStation.cpp`), so
  `DrawingAreaCoordinatedGraphics` makes no layer tree host: Skia paints in the page's process into shared
  memory and sends rectangles, `BackingStoreSkia` keeps them in the client's process, and `WKPagePaint` draws them
  into the caller's pixels, the page's background where nothing was painted. No `PlatformDisplay` exists. Two parts of upstream switch
  compositing on without a look at the setting: a page overlay (find in page with its overlay) and a view transition. A page's process
  that follows them has half a tree of layers and ends at the next scrollbar that comes or goes.
  `RenderLayerCompositor::enableCompositingMode` therefore refuses while the setting is off, and `enterAcceleratedCompositingMode`
  makes no host. An overlay is then not seen; matches are shown by `kWKFindOptionsShowHighlight`, which paints. A view transition is
  skipped, as upstream skips one of a hidden page: `Document::startViewTransition` still runs the page's change, `ready` is refused and
  `finished` kept, and `Document::resolveViewTransitionRule` answers for changes from page to page. Threaded scrolling is off, and
  `DrawingAreaCoordinatedGraphics::updatePreferences` takes the layers of scrolled boxes away with it. EGL and
  GLES are archives to link against: the EGL has no display, a GLES function aborts with its name.
- *A page's process that was taken over.* `isUpdateOfThisView` drops an update whose view is not of the size that this process gave
  last, whose scale it never gave, or that lists more rectangles than an honest process sends. The area to scroll is cut to the view.
  What the client is told to draw again is cut to the view as well. A page's process that sends no picture is waited for once,
  for half a second, and then not again until it has sent one (`m_isUpdateOverdue`).
- *Input* is WebKit's own events (`NativeWebMouseEvent`, `NativeWebWheelEvent`, `NativeWebKeyboardEvent` wrap them).
- *A context menu* is the client's: `WebContextMenuProxyThylacine` hands it the items and the place
  (`WKPageSetPageContextMenuClient`), and shows nothing when the client has none of that. A page's process that sends a menu
  without the hit test's result fails a `MESSAGE_CHECK`; the code behind it takes the result for given.
- *Processes.* `ProcessLauncher::launchProcess` spawns through `posix_spawn`, with the child's end of the channel as
  descriptor 3 and `/dev/null` as 0. Descriptors 1 and 2 are a pipe: `showWordsOf`, a thread for each child, writes on the browser's
  own error output what comes through it, line by line behind the child's name and number, each cut to 400 characters of
  printable ASCII and all of them together to 256 KB. (A child that held the terminal itself could read it.) Without one of the
  descriptors there is no child. `endChild` waits on a thread
  of its own and kills again every second until the child is gone: until then the number names nobody else, and a process that is not
  confined can hold its end up at a file server until a second kill. A page's process is killed at once. The network's process has
  five seconds after its connection closed, in which it writes what websites stored. A child that
  could not be started leaves the other end with no holder, so the connection closes and WebKit takes its
  usual road for a process that died.
- *The words.* `wordsFor` chooses what of the browser's environment a child is told, and no others: `LANG`, `LC_*`, `TZ` and the number of processors for both,
  `JSC_*` for a page's process, curl's names of proxies, `WEBKIT_CURL_*` and the stores' path (`WEBKIT_STORE`) for the network's.
  `ProcessStart::takeWords` makes them the child's environment before anything of the engine runs.
- *The page's process* is `WebProcessMainThylacine`. It takes its words, waits five seconds at most for the browser's word on compiling, takes
  `CAP_JIT` or switches the compilers off, then starts Skia and the engine. The browser asks corvus on the work queue
  "WebKit: clearances" (`sayWhetherToCompile`), over a connection for that one question, because the window must not wait for corvus.
- *Random numbers.* JavaScriptCore calls `getentropy` through `RandomDevice` when creating its VM. A refusal still ends the process.
  OpenSSL seeds through `getrandom` in the network process. Both paths use `SYS_GETRANDOM`, which requires `CAP_CSPRNG_READ`.
- *Its fonts.* `WebProcessPool::platformInitializeWebProcess` sends the text of the files that the browser's fontconfig reads, the outermost first;
  `loadFonts` gives them to fontconfig from memory. It sorts the names in `/` and adds each separately, since fontconfig
  shortens `/` to an empty name. The pool's fonts take precedence over the system disk's. Directory mode 0755 and
  system ownership prevent the page from adding files. The interval for rescanning the original configuration is zero.
- *Native launch.* The browser opens the selected root with `O_PATH | O_DIRECTORY | O_CLOEXEC`. A directory open for
  listing cannot be walked on a file server. `posix_spawnattr_setconfinedroot_np` requires confinement in the spawn record.
  Any error prevents launch, including a kernel refusing that flag. There is no second attempt with ordinary root privileges.
- *The network's root.* The browser prepares the baked empty directories in `/webkit/network` on its main thread.
  The child can uncover them by unmounting. `MREPL` copies all members of `/etc/ssl/certs` and also places `/net`,
  the selected temporary directory at `/tmp` and, only when kept, the stores at `/webkit/store`.
  The browser already shows `$HOME/lib/webkit/kept` at that last name. Its lock and its own databases remain outside.
  The profile is fixed on first use. A restart reuses the complete tree. An incomplete setup leaves no child and no ready
  marker, so the next attempt starts with the first mount. Only the Linux host uses directory descriptors and child-side setup.
  `isInLibrary` excludes the entire native staging tree and both names of the library from local page reads, even before setup.
- *Local files.* `LocalFileReader` is the browser's handler for the scheme `file`, put in place for each page by `WebPageProxy::platformInitialize`. A path has to be
  absolute, without a NUL and in its shortest form (`LocalPlace::plainPath`), and the process's `LocalPlace` has to hold it. It reads on the work queue "WebKit: local files",
  without waiting for a writer (`O_NONBLOCK`) and only what is a regular file. The questions of all pages wait in one queue: one file is read at a time, and none
  for a process to which more than 16 MB are sent and not received. A question weighs 2 KB and its address (`weightOf`), also when its path is
  refused; with more than 64 MB of them waiting the asker is ended. The page's process answers `AuxiliaryProcess::HasReceived` behind the content, also while it waits for a
  file itself (a synchronous request), and for a process that is gone the answer comes from the browser's own side; so what a page asks for lies on the disk
  until the page can take it. What waits is the address and the numbers of the frame that asked: header and body are let go of before the question is kept (`WebURLSchemeHandler::lighten`).
  A question that the page takes back is dropped. A file that is not there gives an error and no line in a log, for the name is
  the page's and a log goes to the user's terminal. `SecurityOrigin::canDisplay` does not compare the volumes of a local
  page and of what it shows: the page's process has no name for either file. A page shows what it may read there and cannot look
  into it, for every local file is an origin of its own.
- *Who may read where.* Each `WebProcessProxy` has a `LocalPlace`: nothing, one directory, or "has run a website" for good. `WebPageProxy::maybeInitializeSandboxExtensionHandle`,
  through which every load of a local page by the browser goes, gives it (`willShow`). `WebProcessPool::processForNavigation` asks `mayTakePage` of the process it has chosen for a
  main frame and makes a new one when the answer is no: the item of the history belongs to another, `LocalPlace::mayShow` refuses the address, a Blob is not known to be the process's own (its address
  is only what its maker wrote; whose it is says the item: `wasWrittenBy`, the process that added it or wrote the page's own state into it), or the browser itself asks for a page whose place (`placeOf`) is not exactly the one that
  the process has. A process that has a place and has shown nothing yet takes the page that it was made for and no other.
  `continueNavigationInNewProcess` and `didCommitLoadForFrame` mark a website's. WebKit's own lists
  (`checkURLReceivedFromWebProcess` and the history behind it) are not asked, for a page's process can write into them. More questions go to the place:
  `mayGoToLocalPage` (the way to a file that neither the browser nor the item of the history names, letter for letter, is ignored; the browser's leave, `m_leave`,
  is one navigation and one address, taken once and ended by the next load, by a stop and by a change of the process; also for a page that opens another one, and where a server sends it on), `createNewPage` (answers that there is none),
  `decidePolicyForNewWindowAction` (refuses), and `mayBeAddressOf` for what a page says of its own address: at the beginning of a load, where it was sent on, at the commit and within
  the same document (each a `MESSAGE_CHECK`).
- *Whose item of the history.* `WebBackForwardListItem` knows its process (`belongsTo`): the one whose page made it (`wasMadeBy`), or the one that the browser has sent it to since (`giveTo`, `ProvisionalPageProxy`). An item that a page makes has no time before
  (no load follows a `pushState`, so nothing would end it, and the next Back would put the first moment back). From `giveTo` until the new page has come it keeps the item as it was (`m_before`: whose it was, its state, its frames). What the page before writes in that time goes into the kept state too, frame by frame (`didWriteFrame`, `didSetChild`, `didClearChildren`); what the next one's process writes, an echo of the old state among it, does not. `takeBackFrom` puts that back when a provisional page ends without a commit, whatever its process has written (what the page that had it goes on to write meanwhile is taken into it: `wasChangedBy`): a new process writes
  its own empty page into the item before it asks for anything. `pageCame` ends it at the commit. `isClosedTo(process)` is the one question: the item is another's and
  one of the two has to do with a local page. `WebBackForwardList` asks it before an item is changed, cleared, gone to by a message or its frames are given other numbers, and passes such a message over: an
  honest process may still send the last place it was scrolled to. `stateFor` is the only way on which a state leaves the browser, also when a page is attached
  to a new process (`SetCurrentHistoryItemForReattach`). Whom `isToldTo` refuses hears numbers, `about:blank` and sequence numbers of no document. So a page cannot say where the way back leads: at the head of `decidePolicyForNavigationAction`
  the browser itself puts the item's address into the question before anybody decides on it. A lock on the list (`lockHistory`, `lockBackForwardList`: the next page takes the place of the one that is there) is dropped when the item shown is closed to who asks,
  and when the list has gone on since the question (`API::Navigation::giveItemOfItsOwn`). A local address that the user asks for goes first to the process of the page that is there, only for it to ask whether it may go:
  whom its place does not let show it hears `about:blank` (`keepBackLocalPage`), and the browser puts the address into the question. A load also carries who asked for it (`LoadParameters::requester`, `originatingFrame`), and that is the page that was there: `keepBackLocalPage` takes out all that tells of a local page (the addresses, both origins, the policy that names its directory, the frame's name, and the address that a page sent on from) when the process that hears of it is another than the one that asked and may not show that page. `isTreeFor` looks at every state that a process brings (each frame has a number, new to this item and once in the tree), `mayHangBelow` at a frame that is put below another.
  `pageCame` hands the items of one document (`pushState`) on together at the commit, when the same page came back. An item that was given for another page (`holdsAnotherPage`, a load that takes the
  place of a local page) takes nothing for a frame until the page's own state is written, and that clears the frames of the page before. A commit that brings along a state for the history (`redirectReplaceFrameState`) ends its process:
  this engine loads items in no way that sends one. The state that travels to a new process is the main frame's (`copyFrameStateForBackForwardNavigation`). `swapToProvisionalPage`
  cancels the `SessionHistoryTraversalQueue` when either process has a place.
- *Whose load.* The number of a navigation can be guessed, and the network's process hands on the one that a page's process gave it. `WebPageProxy::ownNavigation` stands at the head of every
  handler that is told what became of a load: the number counts when that navigation belongs to the asking process, the frame is the main frame and the item is not closed to it; else the
  message is one without a number. A question (`decidePolicyForNavigationAction`) loses a frame's number or a foreign one. The process that a load is given to is noted also when it is the page's
  old one (`setProcessID`). While the browser looks for a process the address may be changed by an honest answer of a server; it has to be the one that the process was chosen for (`chosenFor`), or the
  load ends. After the main-frame and process checks, `restoreBrowserRequest` in `NavigationIdentifierPolicy.h` uses the browser's request for the first policy
  question about its own navigation. An earlier action, a redirect, history, reload, local files and substitute content skip restoration.
  The current request supplies the method, body, headers and parsed URL. A same-host HTTP upgrade uses WebCore's port mapping and preserves the fragment.
  Before comparing HTTP and HTTPS requests, the browser marks the load as a main page and uses its final URL as the first party.
  A continuing load skips the usual main-frame setup. The comparison distinguishes all three site dispositions in both requests.
  Typed addresses leave the disposition unset for the receiving loader. In patch 0014, `WKNavigationActionCopyRequestForNewTab` accepts only a GET
  without a body for HTTP, HTTPS or a file. `requestForNewTab` in `NewTabRequest.h` compares `pageLoadState().url()` with the destination
  through `sameRequestSite<RegistrableDomain>`. Different sites, a local file or a page without a website force the copy to cross-site. Matching sites preserve the original disposition, including cross-site and unset.
  The copy carries a `LinkSource` even when its origin is unknown. A website requester uses the browser's frame origin when the frame belongs
  to the tab and the source and requester agree with it. Its URL contains only the origin. No file path, gesture or policy goes with it.
  `WKPageBeginLoad` passes that source separately to the navigation. `isFromAPIClientRequest()` still covers the link for request restoration and
  identifier checks. `isRequestFromClientOrUserInput()` is false. The first policy question sees no previous action. The requester travels in
  `LoadParameters` and the browser restores it on the policy action. This gives WebCore the initiating origin for Fetch Metadata.
  File links use the same directory and `giveLeave` as before, with the direct input flag clear.
  `WKURLRequestCreateForHistoryFallback` builds a fresh request from the address, marks it cross-site and attaches
  an empty `LinkSource`. The requester is unknown. A lost history step therefore uses the same paths for web and file
  loads as a link with an unknown source. A step that can still reach its entry keeps the engine's traversal rules.
  `WebKit::Visit` belongs to the browser. `API::Navigation` holds the pending copy. Only a main frame commit publishes
  it on `WebBackForwardList::itemOfPage()`, even when the list points at another pending step. A same-document entry
  inherits from the same process and document sequence. Replacing the state in place keeps the visit outside `FrameState`.
  Direct input comes from the browser. `visitForPageRequest` checks the sender, the source frame's page and the
  committed origin. For a link into another tab, the top site for cookies comes from that source page. When
  `createNewPage` hands the load to another process, it computes the visit before moving the frame information.
  The callback owns a copy, and `loadRequest` copies it onto the navigation before sending the request.
  `Visit::fromLink` and `didRedirect` compare the registrable domains for cookies. A link's Fetch Metadata site
  also depends on the scheme. A typed address redirected within its registrable domain stays direct. A change of
  scheme can still restrict cookies in `CachedResourceLoader::updateRequestAfterRedirection`. The commit keeps
  that restriction. Leaving the registrable domain or losing the source gives the conservative answer even on return.
  The destination origin bounds reuse when an entry's address changes. The visit retains no source address or gesture.
  `willRevisitItem` takes the target's record before sending a reload or history step. `WebCore::VisitSource` carries
  the Fetch Metadata site, the SameSite decision and their role in `ReloadVisit`, `GoToBackForwardItemParameters`
  or `LoadParameters`. A process receiving only the entry numbers gets the unknown source. WebCore applies the decision
  to a main frame navigation before computing cookies and request headers. Cached and fresh loaders take the same
  record. Ordinary subresources keep their own rules. A page's cookie restriction can only narrow the browser's answer.
  When a redirect moves a first main link load to another process, `loadRequestWithNavigationShared` marks the
  browser's accumulated decision as `isRedirectLimit`. The process can see matching endpoints even after the load
  crossed sites. `CachedResourceLoader` keeps the stricter of its own result and that limit. The limit can only set
  SameSite to false. Within a Curl task every redirect checks the previous request's SameSite mark. This keeps
  a frame or subresource that left its site from regaining same-site status on return. A missing request or
  unspecified mark also gives false.
  Saved repeats keep their explicit source. Direct input reports `none` throughout the first load even when the
  stored visit has lost its direct status.
  Before deciding whether to replace a request, `restoreBrowserRequest` clears the download attribute, owner permissions policy, client redirect history source and
  private click measurement for a named navigation with no prior action or redirect. This includes history and reload, which lack the API mark.
  A page's first question precedes creation of its navigation. A window opened by a page already carries the opening action.
  On replacement the original request falls back to the restored one.
  `decidePolicyForNavigationActionAsync` records a file approval on `Use` only if the asking process holds the original URL in its `LocalPlace`.
  A process that takes over a navigation gets the destination and target history approvals in `continueNavigationInNewProcess`.
  `shouldDropNavigationID` then checks redirects for an earlier action and compares both registrable domains for HTTP and HTTPS.
  On refusal `decidePolicyForNavigationAction` clears the identifier and the reference to the navigation together, before consulting history.
  The cases in `placetest.cpp` use WebCore requests and stand-ins for the navigation and action. A switch to a new process after an answer (`triggerBrowsingContextGroupSwitchForNavigation`) is for the site that the load asks for, and never for a local page (no test).
- *Navigation lifetime.* In round 188, twenty changes of website left all 21 loads in the map. A closed page can lose its message
  receiver before its loaders detach. The process can remain associated with the tab, so process cleanup alone cannot retire those loads.
  In patch 0014, `WebNavigationState::addNavigation` records the process's `WebCore::PageIdentifier` on each load. This identifies
  the particular `WebPage` within a tab. On a process handoff `continueNavigationInNewProcess` clears the old page number before the
  previous provisional page can close and records the new one on attachment. A commit records the page that received the document.
  `willCloseWebPage` clears only the closing process and page's records. It runs on final eviction (`SuspendedPageProxy::close`),
  direct close on a swap and disposal of a provisional page, including a failed return. `m_awaitedNavigation` retains its existing
  completion path. `clearNavigationsForPage` holds the removed loads until the map is consistent because releasing history can close other pages.
  Resuming a page skips close. On Back or Forward, `WebPage::updateCachedDocumentLoader` can replace a loader's number without a detach.
  It sends `DidDestroyNavigation` for the superseded number only when the two differ. For the settled, single-document visits in
  `count-sites`, the active page and at most two cached pages account for at most three such records. Pending loads are outside that bound.
- *Request sites.* `sameRequestSite` in `RequestSite.h` compares full registrable domains for two hosts.
  The network task uses it for a redirect and for the request's relation to the top site. The data store uses it for a download.
  `NetworkDataTaskCurl::upgradeToHTTPS` also requires two hosts with equal registrable domains before consulting transport policy.
  On main-frame redirects `DocumentLoader` updates the first party. The continuing request reaches the curl task before it resumes.
  Standalone downloads and browser preconnects leave the main-frame flag clear.
  If either host is empty, the left domain still matches against the right host for the ordinary site comparison. Local files, data URLs and empty addresses share the empty-host case.
  A blob on the left can supply its embedded origin. A blob on the right still supplies its outer host.
- *What goes by origin.* All local pages have the origin `file://`, and where WebKit compares sites everything without a host has one name (`nullOrigin`), an empty page as well. `keptAs` (`OwnOrigin.h`) makes the
  name under which something is kept: a website's stays, any other becomes `file://process N`, where N is the connection (in the network's process) or the process (in the browser), and no host has a space in it. The
  handlers of `NetworkStorageManager` that name an origin call themselves with that name; `isSiteAllowedForConnection`, which every such handler asks, knows the
  process's own name and refuses the empty one, so a handler without `keptAs` (persistence, estimates, the private file system) refuses a local page. `originStorageManager` gives such an origin no path, as for a private session,
  and the quota for memory; it is let go of with the connection. `NetworkBroadcastChannelRegistry` leads from process to process for websites only, and only for a process that shows a page of that site
  (`mayUseChannel`); a shared worker, which would run in a process without a place, is refused to local pages (`requestSharedWorker`, the page hears `error`); `WebLockRegistryProxy` asks for locks under the process's name. Cookies need none of it: whoever has no host finds none. A cache in memory goes with the last page that uses it, a website's in a private session as well.
- *What stores keep in memory.* `NetworkStorageManager::acquireMemoryQuota(top)` gives the stores under a top site one 64 MiB allowance. `countedAs` groups HTTP and HTTPS by registrable domain across ports. A local page keeps its process key.
  Usage is the sum of `OriginStorageManager::memorySize()`, which asks the stores themselves: `StorageMap` (its size and 256 bytes a pair), `SQLiteMemoryIDBBackingStore` (pages times page size, and the files of Blobs;
  `auto_vacuum = FULL`, for else a database never gets smaller), `CacheStorageMemoryStore` (what a record really holds, whatever the page's process said: `SizeInMemory.h`). `mayKeepInMemory` answers at once and
  measures again after 4 MiB or 64 grants. Deletion always succeeds at the quota check. `setItem` asks it for every memory area, including a website's session storage.
  After a refusal or a check of the room for an index, the measured room is available for smaller grants. The deadline is ten times the duration of the count, capped at one second.
  Further requests leave that deadline unchanged. A cache reduction clears it early. Other stores share the deadline.
  Transient databases draw on the memory allowance even with a disk profile. An index build asks for space for each record's keys before adding them.
  `NetworkStorageManager` checks request URLs for retrieval, deletion and every record of a write. Retrieval accepts a null URL to list records.
  `CacheStorageManager::query` returns a miss if the store has no result for the selected index entry.
  A Cache Storage replacement used to pair the old request with the new response. Adding `Vary: X-Kind` on a second put
  could then miss the very request just saved. `toCacheStorageRecord` derives the URL and varying headers from the incoming pair.
  `putRecords` checks the name limit and prices that pair before queueing it. Only the identifier, key and insertion time
  carry over. The request, its guard, options and referrer all come from the new put.
  `CacheStorageCache::requestSpaceForRecords` checks the whole batch. In memory a replacement needs room alongside the previous record.
  A disk replacement credits the old size, checked again after the asynchronous grant. The storage queue checks the site's memory quota before publishing the index.
  `indexSizeInMemory` includes the disk store's retained URLs and each index copy of the varying header names and values. The memory store has another copy.
  A record with more than 256 names cannot enter the cache. An index that does not fit fails the open with `QuotaExceededError` and leaves the files intact.
  Listing names leaves indexes closed. `DOMCacheStorage::doOpen` asks the server even for a known name, and a match opens an index on demand.
  A cache can still be deleted by name. Its last reference releases the record files even if its index was never opened.
  `CacheStorageStore::scan` counts sizes and removes closed caches one header at a time. Only an index scan collects a list.
  A snapshot bounds the list. Publication checks the entire charge again on the storage queue. A refusal discards the partial list.
  `CacheStorageManager` measures one cache at a time. Each cold disk measurement takes a site read turn without a connection.
  A cache removed before its turn contributes zero. An intervening open lets the measurement use the index.
  Only a started measurement sets `m_sizing`. Deletions debit the pending total only for caches already measured or being measured.
  The final reference drops the empty connection list. The origin still checks `hasDataInMemory` for all stores before ordinary retirement.
  `WebCacheStorageConnection` accepts reads and changes from workers and pages under its connection lock. The requesting thread can start either window.
  A serial work queue handles the replies and restarts waiting work. The sender reserves bytes and the cache's turn under the lock before encoding.
  It retains the IPC channel across the send. The completion checks that channel and drops the reference under the same lock.
  A closed channel cannot advance a new window. The caller's context still owns delivery to script.
  Each keeps waiting inputs in the page process. The first change whose cache is free has priority even if it must wait for the other active changes.
  The read window admits 64 requests and up to 16 MiB or one larger request. Both windows hold each cache reference through settlement.
  One change per cache can be outstanding, with up to 16 MiB across caches or one large change alone. Each holds a reference until its reply.
  A queued deletion owns its isolated request and its `CacheQueryOptions` value through dispatch. The implementation includes the complete WebCore type.
  On disconnect, unsent work fails. An old reply settles its promise without touching a new connection. Reads and name removal stay independent.
  The network process queues up to 1024 waiting changes per cache. `CacheStorageRegistry` counts each connection's input once until the reply, even after disconnect.
  Each kind stops admitting input when that connection has at least 64 MiB outstanding. The last operation can exceed the limit. A write can hold up to three copies.
  `InputCount` also limits each connection to 1024 reads across origins, counting a question until its answer or cancellation.
  Cache opens have their own 64 MiB cap per connection, charging `costOfEntry` plus the name before lookup.
  The reply releases that charge even on cancellation, an immediate error or when multiple opens share an index scan.
  `NetworkStorageManager.messages.in` requires `AllowTestOnlyIPC` for clearing or inspecting the in-memory cache representation
  and resetting the quota update for testing. Ordinary reads and changes use the normal storage interface.
  `readCachesList` treats only `lstat` returning `ENOENT` as an absent list. A present list must be a regular file, read at its full length,
  with a version 4 UUID per entry and no trailing bytes. The entry count does not determine an allocation.
  The storage queue exclusively creates `cacheslist.new`, checks the whole write and flush, then renames it over `cacheslist`.
  A zero count keeps the origin visible to site data clearing even while a page holds the last removed cache. An error leaves the in-memory name change unpublished.
  On its first successful cache-list read a disk manager queues removal of unlisted version 4 UUID directories before publishing the list.
  `CacheStorageDiskStore::removeUnlisted` checks directory types without following links and queues one `Scan::Remove` per name across partitions.
  The original name selects the same serial queue on reopen. Only listed caches enter the initial size. Memory managers skip this step.
  `CacheStorageRegistry::site` groups reads and memory charges by the same top site. On the storage queue each waiting manager has one weak entry.
  It takes one turn, then returns to the tail if it has more requests. A queued page read holds the options and cache identifier. Lookup happens on dispatch.
  A cold disk open for a page or a change holds the cache busy and queues its index scan. A read already holding the turn opens directly.
  A reset withdraws the waiting manager. The active operation keeps the turn until the disk reply, including when its manager has gone.
  Inline replies drain iteratively. Each empty site queue is dropped. A turn can cover a whole cache. `keys()` uses the header path in both stores.
  An internal query takes its cache list only at the front. More than 1024 waiting internal queries yield a miss. A single answer can include all matching bodies.
  A closed peer loses its own waiting questions. An active reply releases its charge. A reset rejects queued reads and prevents old replies from advancing a new queue.
  `reads-beside` checks a second site's response within two seconds and the contents of 3200 answers across sixteen caches in the first site.
  `readRecordHeaders` checks the previous header without loading the old blob. A normal read still validates the body.
  `CacheStorageDiskStore::writeRecords` unlinks the previous external body before every write on its serial queue.
  An open mapping retains the old file. A new external body gets an exclusive create. Inline saves leave the name absent.
  The record follows a full body write. Every write failure runs the same cleanup for both names before the disk queue reports its position.
  A completed scan removes unmatched bodies only after confirming the record is absent. An inline record needs no adjacent body.
  A missing directory entry alone does not establish absence. An unreadable record and its body stay together until removal.
  `Scan::Remove` attempts every file even if the cache was open and its index omitted some records.
  For a missing disk header, only `previous->info` is filled from the live index. The grant rechecks the identifier and size.
  The separate rollback vector takes the old index entry intact at publication, including its URL and varying header values.
  Each old entry can supply one position in a batch. Further matches keep their fresh keys.
  While disk writes run, `memorySize()` includes the previous index entries. Each position with old size O and new size N
  adds max(N - O, 0) to disk usage, holding max(O, N). Completion releases max(O - N, 0) on success.
  The store reports failed positions and whether each record may remain. A failed replacement with a possible record
  restores the saved index entry and releases max(N - O, 0). Other failures release max(O, N). The batch reports a write error.
  Reset invalidates the old generation's accounting. The memory store completes synchronously at the new size.
  `repairs-cache` starts the browser twice in its own test profile. The second start checks a miss on a shortened body, then saves and reads a new body.
  Synchronous replies drain iteratively. A storage lock keeps the index through the open reply and reference. Unlock or connection loss checks unused caches.
  Last release checks again after opens and changes finish. Each connection holds one reference regardless of its local handle count.
  A removed name stays in `m_removedCaches` while a storage lock, outstanding work or a reference remains. Unlock and completion both retry retirement.
  A late scan of a removed cache debits only the generation in which it started. Destruction of the quota manager denies outstanding requests.
  On last release, `CacheStorageCache::close` removes the memory store's records synchronously and returns their indexed size to the manager.
  The name remains available. A disk cache drops only its index. If the last release came between open and use, the first change reopens the cache
  in its active slot and checks the generation before proceeding. The queue stays bounded through that open. Destruction revokes weak references
  before completing pending opens. Walk `reopens-cache` reads and replaces the new page's saved value after each of two local reloads.
  `CacheStorageManager::openCache` charges a new name by its byte size plus one before it creates the cache. The existing-name lookup comes first.
  A new name requires fewer than 1024 caches in the origin, including removed caches with live references. Previously saved lists are read intact.
  Walk `many-caches` checks the same Linux network process before and after 1024 opens, allowing up to eight additional threads.
  `CacheStorageDiskStore::ioQueueFor` holds four serial queues for the process. The unique cache name selects the same queue on every open.
  A background fetch store selects by storage path. Listing fetches can initialize these stores independently of the page API setting.
  Each operation still returns through its original callback queue. The version directory's salt is distinct from the origin's and stays in use.
  A recount includes names and entry costs for both live and removed caches still held. Walk `fills-names` uses wide characters to distinguish byte and character counts,
  checks that reopening an existing cache and adding a short name still work, then checks that the refused name stays absent.
  Standalone Blobs and the number of origins are outside this count.
- *Whose stores a process may open.* `isSiteAllowedForConnection` compares with the sites that `prepareProcessForNavigation` has granted. Two edits keep that question whole: `WebPreferences::createWithLegacyDefaults`
  (what `WKPreferencesCreate` uses) keeps `BlockThirdParty`, so `localStorageArea` takes the partitioned namespace for a frame; and `canConnectionAccessSiteForWebStorage` has no exception for `AllowAll`. A frame's navigation
  grants nothing: without site isolation `receivedNavigationActionPolicyDecision` lets it go on before a process is chosen. Walks `stores-frames`, `stores-framed`, `pries`, `embeds` (both also from a local page); faults 106 and 107.
- *A website for a process.* `WebProcessProxy::hasGoneTo` asks the same list of sites, whose entries come from the browser alone, and `isOnlyFor(domain)` whether there is no other website in it. `mayTakePage` gives a
  process no second website, also when it has shown nothing yet and a server sends the load on, unless it is the asking one, its windows hold each other (`openedByDOMWithOpener`, `hasOpenedPage`) and the load is not the user's own;
  so neither the page's address nor an entry's last process decides. `mayBeThereAt` at the commit ends a process that names such a website as its page's address. `addressToBelieve` puts `about:blank` in the place of
  such an address everywhere else (start, redirect, changed address, a part of the page, `document.open`), and an unreachable address counts only with the browser's own substitute data. `mayHearOfOpener` keeps the
  opener's address from a process that may not know it. The check for the browser's own request is described above. Walks `poses`, `says-part-site`, `says-open-site`; faults 109, 110.
- *Who made a blank page.* In patch 0014, `makerForDisplay` checks the process that sent the message. An HTTP or HTTPS origin needs a site
  the browser sent it to (`hasGoneTo`, which keeps registered domains: the scheme and the exact host stay the process's word). A file origin needs a local place (`localPlace().isGiven()`).
  `WebPageProxy::createNewPage` saves the result on the navigation action before it reaches the window. `WKNavigationActionCopyOriginOfSource` copies only that result.
  At a main frame commit, the same check supplies `m_originOfPage`. A failed check or any other scheme leaves the maker unnamed.
  `WKPageIsBlankWithoutOpener` records a separate fact at that commit. A direct request for a blank address can qualify.
  After `pageCame`, the browser records the result for an unnamed blank on `itemOfPage()`, even if the current index has moved on.
  The bit starts false and stays out of the process's frame state. A reload (including `launchProcessForReload`) or a history step
  can qualify only if that exact entry still carries the bit at the start (`willRevisitItem`) and at commit. A failed load leaves this bit alone.
  `WebPageProxy` remembers its navigation identifier before sending the load if the main frame has no opener. Main frame creation with
  an opener or an opener acquired during the load clears that identifier, even if the opener later goes away. The commit must still
  match the awaited navigation and the page's main frame, whose `WebFrameProxy::opener()` must still be empty.
- *Service workers.* `mayRunWorkersOfSite` lets a living process have a site's workers when it has no `LocalPlace` and `isOnlyFor` the site; the page number in the request is not looked at
  (`establishRemoteWorkerContextConnectionToNetworkProcess`), and `enableRemoteWorkers` asserts that there is no place. In the network's process `scheduleJobInServer` refuses a job that names a service worker's page, another connection or another process's client, and
  every top origin that is no website's. `WebSWServerConnection::{isOfThis, registrationForThis, workerForThis}` and `SWServerToContextConnection::workerOfThisSite` stand wherever a registration, a worker or a job is looked up by its number, for the
  numbers are counters; `FinishFetchingScriptInServer` takes the script of its own job.
  Only an HTTP or HTTPS site receives a first-party grant. The disk cache partitions requests by the first party even if a page asks to turn partitioning off.
  `dispatchFetchEvent` gives the event its navigation preload identifier before `addFetchEvent` can deliver a response that has already arrived.
  `WebSWServerConnection::createFetchTask` uses the registration's client origin for a cache route. `ServiceWorkerFetchTask::fromNavigationPreloader` requires
  a live connection to the worker asked about the load and the same process on the request. The network process checks the worker and derives the sender's origin
  before delivery to a client. `MessagePortChannelRegistry::mayHandOver` claims the pending sender for each open port on both service worker message paths and on shared worker requests.
  Shared worker callbacks check the worker's site (`isWorkerOf`).
  `WorkerOwnership.h` holds the decision for a preload, the test of all domains granted to a process and the exclusion of processes with a local place.
  The requesting process and each pool candidate go through the same worker check. A process with no domain grants qualifies only before its first commit.
  `placetest.cpp` checks these functions at compile time with stand-in objects. It cannot show that the engine supplies the right connection or calls the checks on every path.
- *Clearing HTTP cache entries.* On Thylacine the partition walk supplies each matching key once, using the newest queued header
  before the active write or a disk entry. The main loop collects the headers and applies the same type, partition and origin rules.
  Each snapshot entry owns a header record by unique pointer. The handler borrows it for one call and the map is destroyed on the main loop.
  The partition folder and the decoded key must agree. Removal drops pending writes for the selected keys and shares the serial queue with
  the single active writer. Completion goes to the main loop in the same order. The `remembers` walk checks delayed and immediate clearing,
  the next miss and hit, and a second site's retained response.
  `Cache::clearPartition` keeps one active pass and one waiting batch per partition. The waiting batch holds the requested origins and completion handlers.
  It can cover the entire partition only when a top-level origin asked. The marker stays through removal and replies, so reentrant callers join the next pass.
  The three-pass limit for general traversal also shares the next free pass among waiters. An unfiltered walk includes queued and active headers.
  The directory walker limits outstanding visits to five. The serial writer queue maps each record privately, validates the header range and copies the header
  without copying the body. The mapping ends before another write can replace the file. The main loop receives the record without its body.
  `Storage::clear` filters pending writes by time and type, then schedules file removal after the active write. An answer still under way may be stored later.
  The curl task updates its partition when the client accepts a redirected request.
- *Site names ending in a dot.* The Thylacine curl implementation of `PublicSuffixStore` leaves one terminal DNS dot out of the suffix lookup
  and restores it on a nonempty site name. The cache uses the full host. A bare suffix, dots alone or repeated terminal dots give no private domain,
  so `RegistrableDomain` keeps the full host. `localhost.` keeps its dot. The linked PLACE table checks site equality and direct suffix answers.
- *Ports in service worker messages.* `WebSWServerConnection::deliverToServiceWorkerClient` records each destination immediately before sending,
  both for an existing page and for a newly registered client draining the server queue. `MessagePortChannelRegistry` records only open channels.
  Destruction removes both endpoints and their pending origins and destinations. `placetest.cpp` uses a real registry, `greeted` exercises a navigation.
- *Memory quota lifetime.* On the storage queue each `OriginStorageManager` holds one user of the site's shared quota.
  `MemoryQuota` uses a nullable `RefPtr` for the table's empty buckets. Every live entry owns its manager, and callers take a non-null `Ref`.
  `acquireMemoryQuota` runs only on insertion, `setItem` borrows the entry and fails if it has gone. Both individual and connection cleanup
  call `releaseMemoryQuota`. The last release drops the name and manager, and shutdown clears the two maps together.
  `CacheStorageCache::putRecords` drops timing data before sizing. `SizeInMemory.h` counts method, first party, encoding fallbacks, request body,
  initiator, integrity, certificates and response data. The memory store rechecks the final request after replacement.
  Only disk storage credits the previous record at admission. Walks `fills-cache` and `fills-integrity` require a quota error after 40 to 63 accepted entries.
- *Worker host lifetime.* `requestSharedWorker` verifies the object process before sending an error and checks the whole top site before admitting the request.
  The shared server keeps the domain and embedder policy pending through the host's reply to the browser. The browser's callback aggregator releases the reply
  to the network process last. The host must arrive under a pending key without a live connection. On failure each server retries once for that key.
  `waitsForSharedHost` selects fetched scripts with the same domain and policy and no connection. Remove those workers before reporting errors to their objects.
  The service server takes pending installs and runs before callbacks, checks each current job and clears only a registration without a worker.
  A run receives a null connection, so a fetch can fall back. A later event has a fresh attempt.
  `WebProcessPool` tries an eligible process first. `hasPlaceForWorkers` counts dedicated processes and exits within ten seconds against four slots per pool.
  A connection that opens and dies also consumes its slot. A one-second timer drains at most four delayed answers. Overflow and teardown answer immediately.
  A late shared connection receives a reply without admission. A new empty connection starts its five-second timer. Dedicated processes cannot enter the page cache.
  A refused shared connection releases an unused host before replying. An existing accepted connection stays live.
  On network termination `NetworkProcessProxy` takes references to dedicated shared worker hosts belonging to its stores before disabling shared workers.
  A host may leave its pool on the last disable. The pool still disables service workers. `restarts-shared` checks the host count before and after the restart.
  A service connection created without a client schedules a ten-second check by weak reference and key. Each check confirms the same live connection.
  The last departure also starts this check. A returning client cancels it. All three idle checks respect the same 60-second installation deadline.
  After that the timer stops the installers even if a different event keeps the connection alive. On termination the server takes that job identifier once,
  checks the current registration, worker and job, then completes startup or installation with failure as appropriate.
  `SWServerJobQueue::removeAllJobsMatching` keeps the head when its identifier belongs to the registration's starting or installing worker.
  A departure before startup finishes is remembered on the worker. After startup, departure continues installation once the queue is stable.
  Both paths use `beginInstallEvent`, so a late resolution cannot start a second event. Other matching jobs are removed as before.
  A worker's `update()` reply on the client connection could arrive before the state change on the context connection.
  For the worker's own registration, `jobResolvedWithRegistration` saves the installing worker from the reply before
  `getOrCreate` and applies it before resolving the promise. State notifications still own the transitions and events.
  The registration remembers the greatest worker identifier seen, even after a slot clears. Only a strictly newer
  installer can enter through the reply. The network process allocates increasing identifiers, including on database import.
  Its exit stops all service worker scopes. Pages can outlive it and do not use this ordering.
  `whenActivated` joins one pending run. If it gets no host, current waiters receive failure and the activation event remains due.
  The next waiter can start a fresh run until the event is sent. A message without a host is dropped.
- *What a body names.* `NetworkConnectionToWebProcess::resolveBlobReferences` asks `namesOnlyAllowedFiles` before it puts a Blob's bytes into the request, and so does `NetworkResourceLoader::startWithServiceWorker`, whose
  preload goes past `startNetworkLoad`.
- *What a page's process is told without asking.* `VisitedLinkStore::addVisitedLinkHashFromPage` takes nothing from a process whose `LocalPlace` is given: every page's process maps that table and can try any path
  in it. `VisitedLinkTableController` keeps the hashes of its own local pages (`m_visitedLocalPages`), which gives their links the colour of a visited one until the process ends. `webProcessDataStoreParameters`
  hands out no directory and no salt: the names lie below the home of the user. A website can still ask the table for other websites (a limit that the design names).
- *Where the history stands.* The list moves to an entry when the user goes there, before the entry's page has come. `WebBackForwardList` knows the entry of the page that is there (`itemOfPage`: written by `pageCame`, where a page without an item of its own takes the entry that its process has added (`m_itemToCome`), or the one that its process was given (`isGivenTo`), or else the place of the page that was there, and never the one where the list happens to stand; when the committed process adds an entry, and
  when the list goes to another entry of the same document) and goes back to it (`standAtPage`) when a page that was on its way ends without having come (`~ProvisionalPageProxy`, `didFailProvisionalLoadForFrameShared`),
  when the process of the page that is there ends (`resetStateAfterProcessExited`), and before that page adds an entry, goes on by itself (the head of `decidePolicyForNavigationAction`) or is loaded once more (`reload`). A page that is left for another one is kept under its own entry (`itemToLeave`), and
  what a frame in it does is written below that one (`backForwardSetChildItem`; no test). The page's process forgets the counts it had, as at every change of the list (`didChangeBackForwardList`). A page that comes after all takes its entry with it: at a commit with a target the list goes there,
  unless its user has asked for something else since. When the page before it has gone on in itself meanwhile, the list has lost that entry, and it is put in anew behind where the list stands (`pageCame`; the navigation holds its entry for that, `m_targetItem`), unless it is closed to the process that came.
- *What an item keeps.* In rounds 190 and 191, going to another page on the same site lost form data on return after
  eviction or process exit. A child frame also lost its scroll position. A live page and a change of process both worked.
  Patch 0013 saves before a change of process. In 0014, `FrameLoader::commitProvisionalLoad` saves before `pageswap`,
  since both that event and `pagehide` inside the cache attempt can change a field. Only a new entry or traversal to
  a different entry in the current main frame takes this path. Reload and replacement retain their usual save on close.
  With an image still loading, round 190 lost the words on all three returns in each of `words-early` and `words-early-far`.
  A later review found the same timing issue on ordinary close. Two visits can share a URL, and an image can keep
  `m_frameLoadComplete` false long after the second document arrived. The second visit could overwrite the first.
  Form state belongs to `m_currentItem` until `setCurrentItem` first advances during `transitionToCommitted`.
  Then `m_outgoingDocumentItem` holds the original entry weakly, even if another advance changes `m_previousItem`.
  A missing or expired entry receives no save. `LocalFrame::setDocument` clears the record on installation of either a
  fresh or a cached document. Same-document moves and unchanged frames need no installation. `createItemTree` saves
  those frames before changing their entry.
  Both early calls to `saveDocumentAndScrollState` walk local frames with script disallowed. The walk skips frames
  without a document, in `transitionToCommitted` or still waiting for the new document after the entry changed.
  The early form save requires a matching document and a living render tree.
  `formElementsState` keeps its normal exclusions, including passwords
  and controls with autocomplete off. `HistoryController::SavedPage` holds weak references to the entries actually saved.
  Until the commit returns, even if it is interrupted, `closeURL` cannot overwrite those fields after a failed cache
  attempt or a move to `previousItem()`. The destructor releases the marks on surviving entries. The browser replaces the
  frame's payload in place. The guard keeps no second copy of the fields.
  When a frame goes on, the browser makes the new item out of the one before and of what the frame says (`completeFrameStateForNavigation`), while the
  other frames of the page went on writing into the item before: `takeOtherFramesAlong` (`HistoryController`) gives their items the number of the new one, so that `history.state`,
  the scroll place and the words in forms are found in the item that the user comes back to. Known and left: the two items share one number of the main frame's
  (`frameItemID`), and the back/forward cache asks for that number alone, so going back past both shows the kept page with its frame where it was last.
- *A short page waiting for an image.* In round 190 a small form stayed blank in three trials. Adding text or making a
  later change showed it. The last style change can precede the end of parsing. At that point a short page can fall below
  the visual threshold, and the loader client suppresses layout milestones until the page transition finishes.
  Patch 0014 calls `Document::scheduleVisuallyNonEmptyCheck` after parsing and when the last pending sheet clears.
  A stylesheet or font can also finish without changing layout. `CachedResourceLoader` requests the same check for
  both owned and shared loads. These requests share one pending task with a weak reference to the document.
  It updates layout on the active root document, rechecks the document and view after callbacks and asks
  `LocalFrameView::checkAndDispatchDidReachVisuallyNonEmptyState` to apply the usual visibility and resource rules.
  Only the existing transition callback releases the page for display. `shows-stuck` checks both colour and typing.
- *Connections across tabs* (patch 0015). The curl scheduler defaults to 128 connections in all and six per host so 64 pending downloads can share the network process with page loads. Netd has 256 conversation slots for the machine. The existing `WEBKIT_CURL_*` overrides still apply.
  If `curl_multi_poll` fails, the scheduler waits 50 ms before driving curl again. A large poll can
  be refused under memory pressure.
- *Connection admission* (patch 0019). Before curl gets a handle, `CurlConnectionQueue` on
  the network main thread counts both schedulers. WebSockets use a separate stream thread.
  One credit buys one transfer, including a paused download. The credit returns on the main
  thread after the worker removes the handle. Cancelling a waiter withdraws it immediately.
  A stream identifier remains occupied through teardown and a retry asks for its own place.
  - The UI assigns `NetworkConnectionToWebProcess::webProcessIdentifier()`. A load or socket
    also supplies a page proxy identifier from the UI's allow-list for that peer. The grants
    can outlive a page, so both limits apply. The loader carries that peer through CORS
    preflights, pings, navigation preload, early hints and cache speculation. The frame's
    attribution travels outside its cache key. Unattributed work such as Save Link uses zero.
  - The UI identifies a remote worker's page when granting it. Keep this classification
    alongside the grant until the peer disconnects. A worker and a tab may share a process.
    A new network connection restores `WebProcessProxy::pages()` (main and remote pages).
    The separate IDs in `RemoteWorkerInformation` need a worker grant again.
    For HTTP and WebSockets, all service and shared worker pages together count as one page.
    Restored background fetches, their preflights and worker updates can outlive their clients.
    They share one sender inside that worker group. Both use the reserved deleted identifier
    value for accounting only. No worker grant gives navigation priority.
  - Ordinary limits are 32 per sending process, 48 per page proxy, 120 total and five per
    host and port. Of curl's default 128 and six, eight and one remain for user navigation.
    Smaller positive overrides reduce the reserves, leaving at least one ordinary place.
    Nonpositive overrides keep the port's defaults for admission. The waiting list allows
    256 ordinary jobs per sender, 512 per page, 1024 ordinary and 1056 total. Excess jobs
    fail asynchronously. The oldest eligible user navigation goes first, then ordinary work.
    Before invoking the start callback, move the job to the active list and remove its
    waiting entry by index. Check the same index again for the job that moved into it.
  - For a main request the network process asks the UI about its page, navigation, process
    and URL. Only a live match can take the one claim on an `API::Navigation`. The UI marks
    a navigation it awaits or a link after a fresh activation it sent to that page (one use,
    five seconds). A link opened behind the tab transfers the claim. The claim is for scheduling
    only. Redirects and credential retries on that task still use it. A missing reply gives none.
    Ordinary resources at a host with five slow transfers may still wait, as may a user
    navigation when the reserve itself is busy.
- *Slow consumers* (patch 0024). For an asynchronous HTTP(S) resource load, the curl
  thread counts accepted writes. End a batch on reaching 256 KiB or 64 callbacks.
  The closing write belongs to that batch, so it can exceed the byte threshold by
  less than one write. With eight batches outstanding, pause before copying the next
  write or counting its bytes. Curl retries that write when resumed. Synchronous loads,
  cross-origin prefetch, local files and multipart parsing stay on their existing paths.
  - The last write carries a receipt to the network main loop. A file written there
    returns it after the write. A page load flushes any coalesced bytes at the boundary,
    even for resources usually buffered until completion. The loader keeps the receipt
    under a serial and sends the serial with that data. A reply on the same connection
    and loader removes one entry. Discarding the loader drops all remaining receipts.
    Neither an unknown serial nor a second reply can give a credit back.
  - On the page's main loop, `WebResourceLoader` shares a receipt during delivery.
    A worker bridge looks it up by the main resource identifier and takes a reference into
    its posted data task. The last release replies on the main loop, unless the loader
    has gone. This avoids credit for merely putting bytes on a socket or worker queue.
    With a passed-through fetch the worker can already be consuming the network body
    while its user decides. Hold receipts there until the fetch continuation from 0020
    runs. A cancellation or detach clears the client and releases what it held.
  - Only the curl thread changes the window and resumes the easy handle. Clear the
    pause first because unpausing can synchronously fill the window again. A pause keeps
    the connection place from 0019. On cancellation the usual scheduler removal returns
    it. Late receipts cannot restart a completed or cancelled request. An error on
    unpause goes through the same removal queue and wakes its poll.
  - A synchronous page request waits inside IPC. A synchronous worker request
    runs a private mode for its own data tasks, including for `importScripts`.
    Neither can dispatch other loads' data to free their connection places.
    `workerWaitsForLoad` survives the thread bridge and travels in the load parameters.
    It cannot select synchronous IPC. Only the network process's pending synchronous
    reply selects the page class. Keep worker receipts and avoid sharing an in-flight
    cached resource across that wait. Completed cache entries remain eligible.
  - Both classes skip the low-priority wait before curl. Include the same class on a
    CORS preflight.
  - For every redirect sent to the client, detach and cancel the old curl request
    before asking the client to check the new hop. Five ordinary redirects with bodies
    can otherwise hold all five places needed for their preflights. Keep the task
    and the response headers. A refusal stops there, a manual redirect has an empty
    body and an accepted hop creates a fresh request, including for a pending download.
    Cancellation wakes curl's poll. The scheduler returns the place after removal,
    even when the next hop has already queued.
  - `CurlConnectionQueue` tries normal admission first. Each class can then use one
    extra place per sender, page group and host with port, at most two per class in
    all. A worker also needs its process's main loop, so it cannot use the page class.
    The existing waiting limits and order apply. Recheck both choices on every
    retirement. The multi handle allows four more transfers and two more per host
    than the base limits from 0019. At default settings that is 132 and eight.
  - A service worker may need the network to answer a worker that waits. On a
    subresource load from its own connection, match the service worker's page proxy
    and capture its worker ID and a weak reference to that context. Carry the check
    through preflights, redirects and retries inside the network process. These loads
    skip the earlier low-priority wait so that curl can reconsider them.
  - Try ordinary admission first. When a worker place fits, check on the main loop
    that the sender still has that context and the same service worker has a live
    fetch for a directly waiting worker. Exclude completed events and answers from
    the preloader. A service worker's own request cannot pass this eligibility on.
    Register the event before rescanning this sender's queued requests. The answer
    may share an earlier fetch. Losing the event removes eligibility on the next
    check. An admitted request keeps its charge through handle removal.
  - While the worker waits, another request of the same service worker can use that
    place too. The network process does not know which JavaScript promise will
    supply the answer. The same worker limits apply, with no change to receipts.
  - This bounds data on the way to the page or worker per active request. A page may
    retain data it consumes. Cache admission still has its own limit. Patch 0025
    covers the service worker's outgoing messages after approval.
- *Reading an open fetch response* (patch 0026). While a page is busy the
  loader can append bytes to the body consumer. On the next byte stream pull,
  store the promise first. Feed any buffered bytes to the same published source
  immediately. The first synchronous pull precedes publication. Let the owner
  start the stream and supply initial data. An empty buffer leaves the pull
  pending, including when a blob or form producer has yet to supply its bytes.
  - During enqueue the controller is already pulling. New demand sets
    `m_pullAgain`. The controller handles the returned promise through a
    reaction even when it has already resolved. This also covers a read into
    a caller's buffer that still needs bytes after the first enqueue.
  - Cancellation settles the outstanding byte pull. Check source identity
    again after enqueue before resolving or closing. On success the final
    bytes precede the single close. No extra network event or timer is needed.
  - Linux runs `loads-open`, `loads-open-into-*` and `loads-open-cancels`. Fault 465
    takes the patch back. A worker's small chunks travel as one piece, so
    `loads-served-short` speaks for 0025 and not for this patch.
- *Opening WebSockets* (patch 0021). The stream thread has its own curl multi handle.
  Drive pending connections together. Each completion identifies its stream by easy handle.
  A successful `CONNECT_ONLY` handle stays on this multi through the last send or receive.
  Detach once on close, cancellation or failure, before destroying the easy handle. A failed
  add needs no detach. An individual connection error only fails that stream. A multi
  perform error aborts all attached streams before replacing the multi.
  Pass open sockets to the same poll as extra descriptors. The worker alone edits the map,
  between polls. Each result indexes the stream ID saved alongside its descriptor. A receive
  can close the handle before a write on the same turn. The poll waits up to 20 ms so the
  next turn takes new work and cancellations. A refused poll backs off for 50 ms.
  An open stream gets one read of up to 16 KiB per turn. Try on opening and after every
  positive read, even a short one. TLS can hold more bytes after the socket goes quiet.
  A stream due for another read makes the next poll nonblocking. That turn still handles
  new connections, writes and other streams. After `CURLE_AGAIN` wait for socket readiness
  again. EOF and errors detach the handle.
  The main thread still suppresses callbacks immediately on cancellation and returns the
  place only after worker teardown.
- *Closing WebSockets* (patch 0022). The network main thread counts the upgrade request
  and every frame until written. The curl worker reports partial writes in order. No frame
  follows the close, so a zero count in Closing means the close itself has gone out.
  Start a five-second timer on queueing the close. While the page lives, every positive
  write restarts it. That leaves five seconds for the reply after the final byte.
  A local 1001 (going away) starts a fixed five seconds for a pending write. Once the
  frame is out, shorten the remaining wait to at most 250 ms. Neither incoming data nor
  another 1001 extends the wait.
  A peer can close first or reply before the last write callback. Echo its code and
  reason if it went first, keeping an empty close empty. Wait for the last write when
  possible. Once a valid close arrives, its code and reason survive EOF, a failed write
  or a timeout while draining the echo. No error follows the accepted close. Without
  a peer close, a timeout still gives 1006 locally.
  Keep the web process's departure notice armed during a script close until the network
  reply. A closing socket entering the back/forward cache sends that notice once,
  keeping the client for the close event on return. Other suspensions leave the
  deadline alone. A later departure can shorten the wait but counts only once toward channel
  removal. The other half comes from the network. A peer-initiated close still needs
  the web process to acknowledge it on disconnect or destruction.
  Stop the timer on stream teardown. Destruction of the channel cancels silently, and
  a late challenge reply cannot restart the stream. Only worker teardown returns the
  connection place.
- *Files and the network's process.* `NetworkConnectionToWebProcess::namesOnlyAllowedFiles` looks at the address of a request and at every file in its
  body: a `file:` address is never allowed, a file only when the browser passed it with the connection (`pathsForNetworkProcess`: what the user chose).
  `NetworkResourceLoader::startNetworkLoad` lets a load fail; a ping, a download and a load that becomes one are a `MESSAGE_CHECK`, which ends the process.
  A Blob of a local page is loaded by the process that registered it and by no other (`isLocalBlobOfAnother`; the load fails, nobody is ended). The same is asked before another Blob is made of it, whole, a piece or a part, before it goes along in a request, a database or under a second name, and before anybody hears its size or its kind. A name is given once (`isBlobNameFree`: neither this connection nor the registry has it, and it has no fragment, because the registry looks a name up without one; whoever asks for a name that is taken is passed over), and it is
  noted only when the registry really has a Blob under it afterwards (`noteBlob`). Only the process that registered it, or that holds the Blob, may let go of it (`leaveBlobName`). A download asks
  the same question before it leaves the connection (`toOwnBlob`: another's Blob becomes the empty address `blob:null/`). A page that takes a name back while its frame is on the way to it still has its Blob (`m_ownBlobs`, `m_blobsInUse`). The name begins `blob:null/`, as does one of a frame that a website keeps
  apart, so the rule holds for those too. A page that shows a
  Blob in a frame asks for its name again out of the history when it comes back in a new process, and the name is free by then.
  A file for a Blob is asked for whatever the setting `BlobFileAccessEnforcementEnabled` says, a picture that a local page asks for on its way
  out is an error and no reason to end anybody, and curl itself speaks `http` and `https` only.
- *On a Linux host* the two make their roots by themselves (`LinuxStandIns.cpp`: a user namespace, for a page's process an empty directory, for the network's
  a mount namespace with an empty tree and binds), so the tests see what is still opened by name. There `takentest.sh` speaks as a process that was taken over (built with `ENABLE_IPC_TESTING_API`, which `ProcessStart.h`
  makes an error on Thylacine), `walktest.sh` has a browser without a window (`walktest.cpp`) go back and forth, reload, lose and restore pages with honest and with taken-over websites,
  an engine with `WEBKIT_TELLS` writes down every message to a page's process without a place that holds an address of a local file or the words that the tests keep in local pages, or that lets an honest page speak of another's load, and the test wants none; `stores.html` says what it finds in each store and by whom;
  `littertest.sh` leaves a directory as a killed browser may leave it (2,500 names, links that lead out, 300 directories one in the other) and looks at what the next browser takes away,
  `plantedtest.sh` takes the walls back one by one for all three (`plant.py`; `--taken` passes over invalid messages, so that nobody is ended there: the tests show the refusal), and
  `placetest.sh` asks `LocalPlace` with a table of addresses.
- *Form controls and scrollbars* are Adwaita's, which WebKit draws itself. The corner between two scrollbars is painted only where
  there is one.
- *Files.* Certificates come from `/etc/ssl/certs/ca-certificates.crt`, website data goes under `$HOME/lib/webkit` and,
  without a home, nowhere (an empty path is no directory for its users). `lib/webkit` is made with mode 0700, because the files under
  it have the modes of any file; one that stands there already keeps its mode. It holds `lock`, `own` (what the browser itself opens and empties, `websql` at every start), `kept`
  (the network's: `isOfNetworkProcess` names its stores, and whatever it does not name is the browser's) and `tmp`. Cookies lie in `kept/data/cookies/cookies.db`
  (`defaultCookieStorageFile`); a session without a file keeps them in memory. Fonts come through fontconfig from `/lib/font`.
- *What a page may take* (patch 0015). Each page's process is born in a memory account of its own below the browser's (`ProcessLauncherThylacine`, `posix_spawnattr_setaccount_np`), which may hold 512 MB or a quarter of what
  the user's programs may use together, whichever is less; without an account no page's process starts. `memoryFootprint()` is what that account has used, and `computeAvailableMemory()` its limit, so that WebKit's caches and the collector take their size from it.
  `MemoryPressureHandler` gives back what it can at half and at three quarters of the limit (its own look, every 30 s) and whenever the kernel says that less than an eighth or a thirty-second is left (`MemoryAccount::watch`, a descriptor in the run loop); it rests at least 5 s,
  and twenty times as long as the work took. After critical relief a fresh self query checks the page's
  own use. If still at the limit, the page asks the UI process to terminate it. Both active and inactive
  callbacks give `ExceededMemoryLimit`, the same reason as the launcher's crash check below.
  T27 corrects a missing account incarnation. Every descriptor query used to fail with EINVAL,
  silently stopping the launcher, process pressure handler and browser's watch. `MemoryAccount::Account`
  pairs a descriptor with the incarnation returned by creation or by the read-only watch operation.
  `stateOf` requires that pair. Only `state()` uses the self selector with zero incarnation. An empty
  descriptor must never select self. A refused query reports errno before the monitor stops. A launcher's
  final retry does not repeat the diagnostic. Stop each watch before closing its descriptor.
  The user's watch schedules the window's room timer. It retains no tab across the notice. The timer
  checks pressure again and chooses from the then-current tabs, excluding the front tab and shared processes.
  When admitted, the launcher samples the page's account at launch and on control descriptor
  readiness. The monitor borrows the descriptor and takes a weak reference to the launcher. It stops
  on process shutdown, termination or invalidation, even when the page retains its launcher.
  Optional admission needs 16 free sources before adding one, out of 63 plus the wake pipe.
  A crash always gets a final query, including when there was no slot. Each successful query
  acknowledges the change for its own descriptor.
  A critical level counts only while this account itself has less than one thirty-second of its limit
  left (`MemoryAccount::State::isAtItsLimit`, shared with the page's pressure handler). Pressure in a
  parent account alone says nothing about a particular page.
  `ProcessLauncher::wasShortOfMemory` reports `ExceededMemoryLimit` for a crash during that shortage
  or less than a second after the observed transition out of it. A failed query ends a critical interval.
  Later noncritical readings do not restart that second. The kernel can report memory release before
  IPC closes. An unrelated crash in that second can be misclassified and an unobserved transition
  can be missed. ACCOUNT_QUERY exposes one generation for changes in pressure, limits and refusals.
  A separate refusal count would distinguish a refusal from a pressure cycle. Limits for the other three memory classes
  await measurements on the device. An undo list holds 1000 steps. Whoever makes an account below its own can be read by no debugger from then on.
- *A test counts what the browser keeps* (patch 0016, `WKPageCountRetained`). On request the UI thread walks the page's list, then its outstanding loads, with one set of object
  identities for that call. The live children are in `WebBackForwardListFrameItem`. During a handoff the earlier tree in `m_before` has its children in `FrameState`.
  Count fixed records and the used and reserved space of their vectors, including document strings, policy data, body elements and serialized state.
  Both live items and pending navigations retain a visit. Count the protocol and host strings of its destination origin.
  The port and the two visit decisions lie in the fixed record. Shared strings and script values count once.
  File elements cost their paths. A substring costs its visible extent and header, and the sample reports how many such views it saw.
  A second estimate sums entries in isolation, counting shared storage once per entry. The current entry and the two independent maxima include any earlier tree.
  Loads add the requests, headers, bodies, redirects, frame and action data, substitute data and retained history of the navigation map and both page-held navigations,
  plus the provisional request and URL. The estimate omits allocator overhead, hash tables, opaque attachments, caches and references held only by the window.
  No sample survives the call in the engine. No limit is imposed. See [[sub-boosty]] for the paper screen's `count` step.
- *Workers without a page.* Patch 0013 accounts for dedicated worker processes in the pool. Patch 0015 reads the
  `for-workers` launch option to give each a quarter of a page's memory and excludes them from `WKContextCountPageProcesses`.
- *The clipboard* (patch 0015, `PageClipboard`) is the browser's. A page's process reads what the browser gave it for one paste of its user, until it has handled that key or command, and nothing at any other time; it writes only within 5 s after
  its user's own key, press or command (`WKPageUserActs`), 4 MB at most. How often others copy is not told (`changeCountFor` counts the process's own). Markup and a site's own data go along only when the text is still what a page of this browser copied last, and a site's own data to the same site only.
  When copying a selection, the markup writer, the `user-select: none` cache and the search for
  the first node beyond the selection all use the text iterator's parent rule. A child assigned
  to a browser control's internal slot goes back to its DOM parent. A page's own slot remains
  part of the composed walk. This keeps the closing tags paired with the opening tags and the
  stopping point reachable even when the selection ends inside `details`.
  On Thylacine the editor and script readers check the document's pasteboard origin for both paste and drop.
  When it differs or the source is unknown, both call the same markup sanitizer before using HTML.
  In both passes `cleanPasteFragment` calls `hasAttributes()` before reading `attributes()`.
  A bare element can lack attribute storage. The walk still visits its children.
  Both before layout and after visual serialization, keep only the listed HTML text, list, table,
  image and link elements and their allowed attributes. Drop entire embedded, media, script, style,
  template and selection subtrees. A removed HTML block wrapper such as a form, legend, summary or
  dialog becomes a fresh div with no attributes. This preserves the line break between its contents
  and the next words. Unwrap other elements such as labels in place, keeping their contents in order.
  A nested heading becomes a bare div. A `big` wrapper loses its tags. The two exact class values
  `Apple-interchange-newline` on br and `Apple-converted-space` on span let the editor recognize its
  paragraph and space marks. Take out a newline at either end before layout and restore it once
  after the second pass so that visual serialization cannot double it. No other class survives.
  Before and after layout, font size must be an
  absolute size keyword or an absolute length at most 72 CSS pixels. Vertical alignment takes keywords
  only. This prevents relative sizes from multiplying inside a line of fixed height.
  These vertical bounds leave horizontal overflow to the editor, including unbreakable text.
  Only anchors can have href and only images can have src or srcset.
  Check every picture candidate. Keep web, mail and phone links and image data for pictures.
  Reparse the visual serializer's output in the staging document. Keep only parsed text, colour,
  alignment, list and white-space properties, plus table borders and padding. List markers must be
  keywords. Decoration thickness is excluded. Plain serialization avoids another style merge.
  A matching pasteboard origin keeps its ordinary markup.
  `navigator.clipboard.readText()` and `execCommand('paste')` stay refused. The files that GTK and WPE share for it replace the empty ones of the smaller ports; no message carries a file's name.
- *Files that come and go* (patch 0015). A load that becomes a file is handed to the network's process by the page's, which waits until that is written (`WebFrame::convertMainResourceLoadToDownload`): the browser ends a page's process that has nothing left to load. A download is asked of the client first (`WKDownloadSetTaker`); the network's process writes it into the one directory that it shares with the browser. A file for a page is copied there by the client (`WKFilesCopyDirectory`), and the page gets the
  copy's name as the network's process has it. A page's process keeps the paths that were chosen in it (`pathsGivenToThisProcess` in `FileInputType.cpp`) and takes no other out of the saved words of a form: the network's process ends whoever names a file
  that it was not given, and a page would end again at each reload.
  On either navigation policy path `DownloadProxy` remembers the deciding page weakly, the
  main-frame commit count and the committed URL. The callback page can differ from the originating
  page. `WKDownloadIsFromCurrentPage` also returns the old visit number, local to the deciding proxy.
  `WKDownloadCopyPageURL` supplies the old address even after a later commit.
  A receiving web process may have eight authorizations awaiting start. The ninth is ignored before
  a proxy is created. The start callback frees the slot. Count commits using the UI frame tree.
  Only the network can tell whether a conversion preceded the close of the page's connection.
  At close it retires each unused permission with `DownloadManager::didNotStart`, a cancellation
  sent to the waiting proxy. The same applies to a start without a session, loader or response
  handler. Check the request before consuming the permission. A page may connect after approval.
  With pending starts, the UI sends `RetireUnusedDownloadPermissions` on the same connection as
  its grants at process shutdown. This retires grants received after disconnect or without any
  page connection. If the connection is still open, its eventual close handles them instead.
  A start in flight survives the end of the page process, including a provisional one.
  On Thylacine, the network loader takes the request and response for a conversion from its own state.
  A stored response starts a new download using the last cache lookup request, including redirects
  but before adding validation headers. A 304 may leave a finished network load without a response handler.
  Check for a waiting cache entry after the worker path and before transferring a live load.
  A worker's current request supplies the address even after a redirect. The worker cannot choose the saved byte count.
  Only a response taken from the navigation preload uses its bytes. Cancel any unused preload before
  converting the worker's own stream. If the worker vanishes, its download fails on the file queue
  behind any earlier completion. A worker that still knows only the fetch can close while the browser
  asks for a destination. The network process forwards that close to the registered download too.
  Detach the receiver immediately so a late answer cannot open a new file. User cancellation is silent.
  A failed writer stops the worker before detaching. The worker cannot report a local disk error.
  Live receivers use the file queue. The connection discards late download messages after detachment.
  The taker's `comes` callback identifies a worker response from the network process.
  Patch 0023 keeps the producing worker through the save question and transfer. On the
  network main loop `ServiceWorkerDownloadTask` records its network-generated `FetchIdentifier`
  on the running `SWServerWorker` only if its context connection matches. Registration precedes
  the question. A response from a navigation preload takes a different path.
  A live download blocks the origin and host idle checks, the worker's own termination
  timer and idle eviction. No strong reference from the file queue keeps the worker alive.
  `close()` removes the identifier even when the host already moved its download map.
  The last removal retries ordinary retirement. Another origin may have kept the host
  after the last-client timer for this worker's origin was discarded. Clear membership
  before termination callbacks can restart the worker. A repeated or late close cannot
  release a newer download.
  This is an idle rule. Keep `hasPendingEvents()` unchanged so `skipWaiting` and `unregister`
  need not wait for an unbounded transfer. Ordinary updates can also interrupt a download.
  When the last client leaves, `SWServerRegistration::handleClientUnload` calls `tryActivate`.
  If a newer worker is waiting and the active worker has finished activation and has no
  pending events, `activate` terminates the old worker even without `skipWaiting`. Whether
  to defer this automatic handover for a download remains open (P3). If replacement,
  unregistration or process loss interrupts a transfer, the failure path discards the
  temporary file and reports the loss. Only a completed transfer reaches the final name.
  Patch 0020 takes the reader and disturbs a service worker's response stream as usual.
  When the network process must choose between fetch and download, defer the first read.
  Before sending the headers, store the continuation with the response in the worker's
  fetch task. Only the worker touches this reference. The IPC queue chooses the receiver
  first, then posts the decision with the client. The worker must match both fetch key and
  client to take the continuation once. Take the VM's JS lock for the resumed read. The
  worker task runs outside the usual microtask and a byte stream can convert a queued chunk
  into a JS value immediately. Cancellation holds the response through stream
  cancellation. Teardown drops pending continuations on the worker.
  The native reader alone cannot keep the byte controller's JavaScript pull function alive
  before the first read. The response wrapper stays reachable while the sink has a callback.
  Its mark function visits the stream's children, including the controller. Publish a native
  stream reference under a lock at construction, on both sides of a tee and at extraction.
  The collector borrows that reference under the lock without reading a mutable fetch body.
  Drop the old reference after unlocking. No JavaScript handle survives the response.
  A producer can still fill its own stream queue. An already built body or a loader without a
  readable stream may still have buffered data. Forward its segments in order and split each
  outgoing data message at one MiB, including blob data. A refused send fails the transfer.
  Patch 0025 limits the worker to eight unconfirmed pieces per fetch. Keep an
  offset in the unsent buffer and make each piece only when it fits. The connection
  lock covers this queue, the offset and the outstanding numbers. Never run the
  JavaScript continuation under that lock.
  - Send the first nonempty chunk immediately. While a receipt is outstanding,
    collect chunks smaller than 256 KiB under the same lock. Submit them as one
    numbered piece at 64 chunks or when their total reaches 256 KiB. The chunk
    crossing that threshold keeps the group below 512 KiB. Queue a short group
    before a larger buffer, at EOF or when the last outstanding receipt arrives.
    Thus an open stream can wait for the page to read its last bytes without
    having to produce more. Clear the group on failure or cancellation.
  - The file queue posts a confirmation with its progress only after `writeAll`
    succeeds. Use the original worker connection on the main loop, where a stopped
    download or detached context cannot send. On the page path reuse 0024's
    `DidReceiveDataBatch`. The loader numbers batches across both sources. Only
    its current service worker task can map a returned batch to a piece. The
    preloader and cache still send data independently.
  - Match the server connection, worker, fetch and outstanding piece. A duplicate
    or late reply frees nothing. On the worker, refill from any unsent tail first.
    At eight outstanding pieces the sink skips its next read and saves a continuation
    in the worker's fetch record. For a pushed network response, hold 0024's receipts
    from the first piece. Resume only once the group drains, including any pieces
    already sent when the decision reaches the worker.
  - A live worker waits for the last confirmation before forwarding EOF. During
    shutdown, if EOF has already arrived and all pieces have been submitted, send
    the end marker after them on the same connection. The serial download queue
    still checks each write and close. An unfinished producer or unsent tail fails.
    For a completed navigation still awaiting its decision, the IPC queue retains
    the client. After approval, pack the buffered segments into at most eight
    1 MiB pieces, one at a time. Reject a larger body before sending any bytes.
    No worker remains to process a confirmation.
  - A send or write failure, rejected response or cancellation ends delivery without
    waiting for a receipt.
    Losing the network process stops its service workers. The fetch record owns the
    paused response until resume, cancellation or worker teardown. This bounds the
    transport backlog. It does not bound a script's own queue, an already materialized
    body or the producer-side buffers of a blob loader without an upstream receipt.
  Curl excuses only a receive error on HTTPS with HTTP/1.0 or HTTP/1.1, no length or transfer
  coding and a diagnostic containing `missing close_notify`, `unexpected eof while reading` or
  `Connection closed abruptly`. A partial file or an unknown diagnostic fails the transfer.
  Curl, Blob, data URL and service worker downloads use `FileHandle::writeAll` and `closeChecked` before reporting completion.
  A short write continues with the remaining bytes. The first file error survives cleanup. The worker passes its
  error number back to the main loop, where the request lives. The browser checks the unencoded length when supplied
  and the reported byte count otherwise. Transfer coding, content encoding and worker answers suppress the length.
  Disk sync runs on the browser file queue before rename so the network loop stays available to other tabs.
- *A form takes its files along* (patch 0015). The page of another website has a process of its own, which the user gave nothing. `WebPageProxy::letNameFilesOf` lets whoever gets the
  load name the files in its body: the same process before the answer to its question, another one before its load, and in both cases the load waits until the network's process has heard
  it. The process that asks must have been given each of them (`decidePolicyForNavigationAction`, a `MESSAGE_CHECK`). `m_filesOfForms` remembers which file went to which site from
  this page, the last thousand. Count up to 1000 names per body including duplicates, then use a set for
  exact path comparisons. A new tab receives these paths before the page asks about the load.
  `mayNameAgain` checks the outstanding browser navigation, entry address, main frame body and site/file
  record. `filesToGive` checks the selected process before use and again on a deferred process swap.
  Only that site's process or a fresh one chosen for it may receive renewed grants. Only the entry address
  adds its saved files. Redirects elsewhere take just their request body. Bodyless redirects after consent
  lose the resubmission question. For missing names, search the entry told to this process for one saved
  frame at this address with all those names. This permits refusal without terminating a page whose frames
  moved. It gives no rights. The main frame renewal checks still apply. Unaccounted names remain bad messages.
  `WKPageSetFormRefusedCallback` reports a refusal at the sender, the receiver or a deferred swap.
- *Leaving a page* (patch 0015). After the user's answer, check that the destination process still exists.
  If it died during the question, repeat process selection with the same navigation and policies. Give the
  original completion to the pool once. A second failure ends the load without asking again.
- *Dragging* (patch 0015, `PageDrag`, `WKPageDragThylacine.h`). The page's process keeps what is dragged (`WebPage::keepDragged`) and hears only places (`DragInPage`): one at a time, and after its answer the last one. An element is told first
  that the drag has entered it and says only at the next event whether it takes anything, so the browser asks again every 150 ms while the pointer rests over the page (`PageDrag::askAgain`). The browser gets a picture of at most a million points, with four bytes for each (the page's process says how many, and whoever paints it reads four), and
  whether the page would take it. The hotspot is clamped inside the picture, or (0, 0) without one. A drop asks the page once more whether somebody takes it at that place, twice when the place has only just been entered, and only then drops (`WebPage::dragInPage`); a link that is dropped loads nothing. Whoever began it hears the end of it in every case (`dragEnded`).
- *A `<select>`* is the client's list (`WebPopupMenuProxyThylacine`, `WKPageSetListClient`); without a client the page hears "none" at once. *Words in a page*: `WKPageFindWords` counts the place of the selected one anew from the page, where upstream's index counts steps.
- *One browser of a user keeps data at a time.* A database file cannot be shared by two processes here: its log's index would be a shared
  map of a file. `isOursToKeep` (`WebsiteDataStoreThylacine.cpp`) takes `lib/webkit/lock` with `flock`, and the browser's process holds it until it
  ends, however it ends. A second one is refused, keeps nothing, as without a home, and says so in one line. `SQLiteDatabase::open` asks for
  `EXCLUSIVE` itself, so that a build for Linux meets the same rule, and waits up to 6 s: the network's process of the last browser has 5 to
  end. A file that cannot be opened or read is neither broken nor empty: `CookieJarDB` deletes its file only when SQLite calls it corrupt and
  keeps this session's cookies in memory otherwise (`saysThatFileIsBroken`, `continueInMemory`), and `SQLiteStorageArea::isEmpty` answers no.
  A database that another process has is left as it is.
- *Cookies between sites* follow RFC 6265bis: `CookieUtil::parseCookieHeader` reads `SameSite`
  (nothing said, or something unknown, is `Lax`), `CookieJarDB` keeps it, and `searchCookies` leaves out what may not go with a
  request of another site: `Lax` cookies go only with a safe walk of the top frame, `Strict` ones never. Setting one obeys the same
  line, and only `https` makes a secure cookie, writes over one or stands another of its name beside it (`hasSecureCookie`: the same
  host, one above it or below it, the same path or one below). `NetworkDataTaskCurl` judges each redirect again: a request that its
  own site moves to another is a request of another site. A request without credentials (`ResourceRequest::allowCookies`: `fetch` with
  `omit`, or to another site with `same-origin`) carries no cookie and its answer sets none (`appendCookieHeader`, `handleCookieHeaders`, a
  WebSocket's handshake as well). One site keeps at most `maximumCookiesPerSite` cookies
  (`deleteSurplusCookies`: ended ones go first, then unprotected ones, the oldest first) and gets all of them, and a cookie that a
  past date ends is deleted.
- *What a cookie may say* (the same RFC). `CookieUtil::domainMatch` wants the host itself or a domain above it with its dot, and never a part of an
  address. `parseCookieHeader` refuses control characters. A cookie without a name is judged by the name that a server reads out of it (`nameAsRead`), and `__Host-` and
  `__Secure-` count in any case. The jar holds bytes; scripts read and write them as UTF-8, each name and each value for itself, so that one
  cookie that is none garbles no other (`bytesOfText`, `textOfBytes`). A host that is a public suffix itself keeps cookies for itself alone.
  A cookie that a page's process hands over ready made is judged like one from a script (`CookieJarDB::setCookie`).
- *Hosts that want https alone* (RFC 6797): `HSTSPolicies` of the network session
  keeps them in `cache/HSTS/hsts.txt` (at most 4096, and 64 of one site: `makeRoom` takes from the site itself first, so that no site
  can push the others out; inside a site, `makeRoomInSite` gives each name of the next level half of what its parent has and takes from the
  newcomer's own side, never a promise that stands above it, so that a user's page on a shared site cannot push out the site's own), `NetworkDataTaskCurl::upgradeToHTTPS` sends a page's own request there at
  once, as if its server had redirected it, and `noteTransportSecurity` learns from https answers alone whose certificate was
  checked, and only from the page's own host. Requests of a page for its parts are not upgraded (libsoup's port draws the same line):
  the upgrades of many hosts would tell a site who was there before. Every answer moves the end of a promise in memory; the file is
  written when it is off by a tenth of the promise's length or by a day.
- *Website origin and HTTP partition.* `OwnOrigin.h` checks the HTTP(S) tuple against `fromURLWithoutStrictOpaqueness(origin.toURL())`.
  This leaves the decoder available for internal file origins. A new service worker job enters through `scheduleJobInServer`.
  `WebSWRegistrationStore::importRegistrationsForOrigin` validates the requested origin and filters both storage layouts by exact equality before installation.
  Internal update jobs reuse the registration's top origin, including for imported scripts in `SWServer::createScriptRequest`.
  `NetworkResourceLoader::canUseCache` requires an HTTP(S) first party. `NetworkCache::Cache::retrieve` checks this too for preload and update callers.
  The port does not store or retrieve cross-site prefetch responses. For `Clear-Site-Data`, the loader checks the top domain against the current request.
  `NetworkProcess::deleteWebsiteDataForOrigin` visits only the nonempty top partition. A matching top and client clears it all, otherwise only matching response origins go.
  The `remembers` walk checks this with one resource cached under two different top sites.
- *The disk cache keeps every body in its record.* `shouldStoreBodyAsBlob` says no here: elsewhere a large body is a file of its own
  that its records share by hard links and that is filled through a shared map, and the C library has neither. What a database keeps
  beside itself is copied where upstream would link it (`hardLinkOrCopyFile`). No call tells a program how much room a disk has, so the
  cache takes the smallest size that upstream has for a browser, 100 MB, and counts the sizes of its files as they are.
- *Answers from the cache alone.* `NetworkDataTaskCurl::resume` refuses a request with the policy `ReturnCacheDataDontLoad`: the loader has asked the
  cache by then. A page asks so with `only-if-cached`, and the engine itself on the way back to a page that a form had sent for: it learns
  from the refusal that the form would be sent again, and loads once more as `NavigationType::FormResubmitted`, which the client may refuse.
- *A service worker's script* of a page of memory or more is written with `write`, checked and mapped privately (`mapToFile`, WTF), and one that did
  not get written whole is deleted. Upstream fills the file through a shared map, which the C library refuses: the worker was gone at the next start.
- *Databases in memory* (all of them without a home, and those of other sites' frames always) have a directory of their own for
  what they keep in files: `SQLiteIDBBackingStore::addRecord` makes it in `/tmp` at the first Blob, `~SQLiteMemoryIDBBackingStore`
  deletes it, and `NetworkProcess::didClose` closes the storage behind its last sync, so that the destructor runs. A private session refuses Blobs in databases (upstream's rule, webkit.org/b/156347).
- *Canvases without a page* (`OffscreenCanvas`, in workers too) are on, as in GTK and WPE: their pictures reach the page through its
  ordinary painting.
- *A host without hyphae.* The port also builds for the Linux host that builds it: `CMAKE_SYSTEM_NAME` picks
  WebKit's unix sockets there and leaves the native calls out. So a page can be painted and judged
  before there is a device. `usr/ports/webkit/tests/linux/` holds what is asked there and not on the device: `keeptest.sh` with a test server
  of several names (which cookie goes where, what a second browser gets), and `storetest.cpp`, linked as `pagepaint` is, which asks
  `CookieJarDB`, `NetworkStorageSession` and `HSTSPolicies` directly.

**The engine's gate.** `tools/interactive/ls-webkit.exp`, as the logged-in user: it paints `usr/ports/webkit/tests/page.html`,
takes the PNG over the console, and `tools/interactive/page-look.py` looks for known colours at known
places. The judge must refuse a blank page. `tests/reach.html` asks for what a GPU paints elsewhere (3D transforms, filters,
animations, large canvases, WebGL): the page's title says whether a script met something wrong, the judge looks at the
picture, and with `#moves` the same page has to live through sixty frames of everything moving at once and a view transition.
A page that goes on after it was loaded ends its title with `...` for as long as it does, and `pagepaint` paints it after that. It asks
the page itself for the title (`document.title`): the browser is told a new title in a message of its own, which may come after the one that
the page was loaded. `tests/loop.html` puts the time of a loop into its title: with
the compilers on it must take at most half of what `JSC_useJIT=0` takes, and both sums must be right. `tests/eats.html` takes 16 MB after 16 MB
and is for the window's scenario, `ls-halcyon-session-boosty`. `tests/keep.html`
comes over HTTP from the device's own `httpd`, with `pagepaint --keep` (the default data store in the place of one in memory): the
first load leaves a word in a cookie, local storage, a database and a script's cache, and 100 KiB in the last two, which keep that
much in files of their own, an answer in the disk's cache and a service worker whose script is larger than a page of memory; the second, a
program with processes of its own, has to find all of it, the cookies' file has to lie in the home, and nothing where the program was started.
`tests/hold.html` keeps the same stores open and is never done: a program beside it has to say that it keeps nothing, and after the first one was
killed the next has to find everything. `/bin/mycelium-probe` in the engine's place says what a page's and the network's process can name, and
how many files of the fonts' directory it could read to their end, and the length and a sum of one font and of the certificates; all of that has to be
what the same program says from the shell. Over TLS
a peer on the host whose CA nobody knows has to be refused, and `https://example.com` has to load with the machine's own certificates, when the host
can reach it (with another name for the browser: a server that is not ours is not told this one's). A page that is not there
is said not to have loaded and ends with 1, and no process of the engine is left.

## Data structures

None of its own.

**The collector's scan (gcpark, patch 0003, `dec-2026-10-12-jsc-cooperative-scan`).**
JavaScriptCore's conservative scan suspended every thread in the heap's group
but the scanning one, and when a stop-the-world found the mutator without heap
access the collector thread conducted and suspended it -- fatal here (found
2026-10-12; jsc exited 127 at the first collection that stopped the world while
its one JS thread waited or idled with the JSLock dropped). On `OS(THYLACINE)`
a thread now *parks* whenever it releases heap access: `Heap::releaseAccess`
(before its fast CAS) and `releaseAccessSlow` (again before its clearing CAS,
because finalizers may have run in between) call
`MachineThreads::parkCurrentThread`, which captures the callee-saved registers
(`DECLARE_AND_COMPUTE_CURRENT_THREAD_STATE`, the same capture the scanning
thread uses on itself) and COPIES the stack from that point to the thread's
origin into a per-heap, per-thread image. Acquiring access unparks
(`acquireAccess`, both arms), and so does entering the JSLock on access some
other thread holds (`JSLock::didAcquireLock`), so an image is never older than
the thread's last use of the heap. `gatherFromParkedThreads` replaces the
suspend loop: every group thread other than the scanning and conducting ones
must be parked, its image goes to `ConservativeRoots`, and a thread that is not
is fatal with a `FATAL: the conservative scan found thread N ...` line. Records
of threads that left the group are pruned at each scan.
The image is a copy, not a recorded stack pointer as Go keeps for a goroutine
in a syscall: the frames between the releasing caller and the park point may
hold the only copy of a caller's callee-saved register, and they are reused as
soon as the release returns. It is complete because a thread without heap
access cannot obtain a cell it did not hold at the release.

## Concurrency

Baseline plans compile on `JITWorklist` threads: the worker's publish (svc
103: `IC IVAU` broadcast + `DSB ISH`) and the main thread's
`crossModifyingCodeFence` (`isb`) before `installCode` discharge the
cross-PE contract of `SYS_ICACHE_SYNC` for Baseline. The DFG adds two
writers that are not the thread that runs the code next: the collector, which
patches with the world stopped while the JS thread is parked, and a JSLock's
previous holder on another CPU. Both are covered by the ISB in
`MachineThreads::unparkCurrentThread`, which every resume passes (see
Mechanism). The FTL's compiler threads are the DFG's rule again (the
finalizer's fence). Wasm's exit stubs, written off the JS thread, are fenced
where an instance is created (B-2e1). BBQ and OMG code reaches threads that
pass no fence: upstream suspends every VM thread to publish it
(`resetInstructionCacheOnAllThreads`), and here that function is
`SYS_ICACHE_SYNC_SPACE` (B-2e3; [[dec-2026-10-13-wasm-space-sync]]), which
interrupts every other CPU running a thread of the process and returns once
each has taken the interrupt; a thread not running takes an `eret` before it
runs (B-2e2, [[sub-kernel-sched]]). It is called under the CalleeGroup's lock
(and the tier-up counter's); the kernel's wait takes no userspace lock.

JSC's GC and compiler threads exist as pthreads. B-0 recorded that the
collector's stop-the-world uses `Thread::suspend` "and no B-0 workload reached
it"; one JS thread was enough, and gcpark replaced the suspend with the parked
images. A record is written only by its own thread while that thread holds
heap access, and read only by the scan, which runs with the world stopped
(`Heap::gatherStackRoots` release-asserts it): no thread but the conductor can
hold access then, and a released thread cannot reacquire it until the world
resumes (`acquireAccessSlow` parks on `stoppedBit`). The thread group's lock
guards the records as well; records are per heap, so a thread using two VMs
cannot race one VM's scan with its record for the other. `Atomics.wait` blocks
holding access in this WebKit, so it is not a release and needs no image. The
remaining `Thread::suspend` users (a sampling profiler, signal-based VM traps)
stay off, and Wasm's instruction-cache reset no longer suspends (B-2e3); a
kernel thread suspend for the others is a separate question.

## Invariants enforced

- **[[inv-i12]]** (W^X, and I-42: JIT is a capability). No page of the pool
  is ever writable and executable through one alias; the writer alias is
  named only by the sealed, execute-only thunk; every write is followed by
  the fail-loud `SYS_ICACHE_SYNC` publish, and the thread that next runs
  patched code synchronizes its own CPU first (the `eret` after its own
  publish, `crossModifyingCodeFence` before installing a compiler thread's
  code, the ISB in `unparkCurrentThread` after any other CPU's, and for
  BBQ and OMG code the space sync before it is published); without
  `CAP_JIT` the pool is empty and nothing is generated.
- The thunk's bounds: no write through it lands outside the region
  (witnessed by `thunk-oob`).
- Root completeness without suspension: every cell a thread will use after it
  reacquires heap access is in the image it parked (witnessed by `ls-jsc`'s
  gc legs: an object held only in a JS frame across a released wait survives
  40 rounds of collection, and jsc exits 0).

## Error paths

A refused `SYS_JIT_CREATE` or `SYS_JIT_CREATE_SEALED` leaves the reservation
empty (the region is destroyed if the thunk was refused), `canUseJIT` is
false, and JSC runs the LLInt and IPInt; EACCES is the deny path and prints
nothing, any other errno is logged. A write outside the pool executes the
thunk's `brk` and the Proc dies of `snare:brk`; a failed publish is a
`RELEASE_ASSERT`, and so is a failed space sync (the call returns 0). A Wasm
exit stub the pool refuses fails the module's compile with a `CompileError`,
or an instance's with a `LinkError` ("Out of executable memory at stub
generation" either way); a BBQ or OMG compile the
pool refuses leaves the function on its current tier.

A thread in the heap's group that is neither scanning, conducting nor parked
when the scan runs is fatal (`FATAL: the conservative scan found thread N
running without a published stack image`), never skipped: skipping it would
lose its roots silently.

A page's process that dies is told to the client (`webProcessDidTerminate`); `pagepaint` ends with 1.
A program path that cannot be started is a log line with the reason and ends the same way. A GLES function that is reached
after all prints `nogl:` with its name and aborts.

A WebKit `CRASH()`/`RELEASE_ASSERT` is `abort()`. Since gcpark-b (2026-10-12)
a Pouch `abort()` dies of `snare:abort` ([[sub-pouch-process]]): the console
prints `user fault: pid=… reason="snare:abort" … pc=… lr=…`, so a crash
names its program counter without any diagnostic build, and a parent's
`waitpid` reads `WIFSIGNALED` `SIGABRT` (`ut` sets `$status` 134 under job
control and 1 on a plain wait). Before that it was a SILENT `_Exit(127)` —
the same number `ut` reports for "command not found", and `ut` does not
clear `$errstr` after a success, so a stale "spawn failed" could sit next to
it. B-0 lost an hour to exactly that pairing, and gcpark's first stop-the-world
death read the same way. The diagnostic that ended B-0's is twelve lines: an
`abort()` override linked ahead of `libc.a` that prints return addresses via
`_Unwind_Backtrace`, symbolized with `llvm-nm -n --demangle` (return
address − 4); the user-fault line's `pc` and `lr` now give the first two
frames for free.

## Performance

`fib(30)` = 832040 in 71–72 ms on the LLInt (HVF, M2). With the Baseline
JIT (B-2c, HVF, one run of `ls-jsc` on 2026-10-12): SunSpider 1.0.2 totals
112 ms with the JIT and 352 ms denied (each test the mean of three runs);
the 2e7-iteration int32 loop takes 442 ms against 931 ms. With the DFG (B-2d,
HVF, `ls-jsc` on 2026-10-13, one run): SunSpider 68 ms with every JIT on, 105
ms with the DFG off, 346 ms denied; the loop 193 / 433 / 917 ms. With the FTL
(B-2e1, HVF, three `ls-jsc` runs on 2026-10-13): SunSpider 95 / 91 / 97 ms with
every JIT on, 68 / 82 / 69 ms with the FTL off, 107 / 111 / 106 ms with the DFG
off, 342 / 367 / 347 ms denied; the loop 220 / 221 / 220, 192 / 193 / 193,
437 / 435 / 435 and 1008 / 916 / 915 ms. The FTL makes both short runs slower
in every run (its compile costs more than these runs save); claiming any FTL
gain needs a longer benchmark.

## Prosecution

- The three tolerances are probe posture. None may survive into a shipped
  browser: each either leaks VA (F3), never returns memory (F4), or removes
  a safety net (F5 guard pages; F7's suspend is answered for the collector
  by gcpark and stays fatal for every other user).
- The pin is a tag AND a hash; a codified build must check the hash.
- The JIT landed (B-2c): `cacheFlush` is live, this dossier is `audit: hard`,
  and the surface has its own row in `docs/AUDIT-TRIGGERS.md`. Prosecute: the
  thunk's bounds and encodings (the header is the one source; JSC and the
  probe both build from it), every pool write funnelling through the thunk,
  every write followed by a publish, the tier gate surviving every flag, and
  the deny path. B-2d (patch 0004) has its own row: enumerate every thread
  that writes code and show the thread that next runs it synchronizes its CPU
  first; no multi-instruction rewrite of a range some thread is executing;
  the 26-bit release check, now upstream's; the tier gate with the DFG on. gcpark (patch
  0003) has its own row: prosecute that every
  release of heap access parks and every acquire unparks, that the image is a
  copy covering the callee-saves and the stack to its origin, the exclusion
  that keeps records stable, and that no `Thread::suspend` caller is reachable.
  B-2e1 (patch 0005) has its own row: every FTL rewrite placed under B-2d's
  rules, the multi-instruction property-cache rewrites on the JS thread only
  and never inside a range it is executing, the two plan consumers' fences
  covering every path to the stubs, the tier gate with BBQ and OMG still off,
  and the worker stack size. B-2e3 (patch 0006) has its own row: every path
  that publishes BBQ or OMG code or retargets a call to it reaches the space
  sync after the write and before the publishing store; no tier drops a null
  check on a fault; a refused stub reaches a `CompileError` on every route.
- The message layer (patches 0007 and 0008) has its own row. The other side may be
  hostile: every field of a header can hold any value, and a claim names exact rights and
  kinds. Prosecute also what a peer can make this process hold, how a closing connection ends, that a
  monitor is stopped before its descriptor closes, that no wake is lost between the
  loop's lock and `poll`, and that a claimed end is made not to wait by the side that
  claimed it.
- The birth of the two children (patch 0013): what else they hold than `ProcessStart.h` says (`mycelium-probe` in the engine's place lists it), and what the network's process reaches from its prepared root;
  that nothing a child sends or writes reaches a terminal unfiltered; that no request of a page's process names a file without
  `namesOnlyAllowedFiles` being asked (a new message that carries a `ResourceRequest`, a path or a form's body is one more place); that the grant is asked for
  the number of a child that was not yet waited for; that a browser without corvus, without fonts or without descriptors still starts or says why;
  that no message of a page's process, and no order of them, widens its `LocalPlace` or gives one to a process that has run a website; that every way on which the browser loads a local page
  passes `processForNavigation` or a process that has its place already; that every way by which a process writes, reads or shows an item of the history asks `isClosedTo` (a new message
  that carries an item's identifier or a `FrameState` is one more place), and that every one on which a state goes out passes `stateFor`; that no number and no name that a process gives is taken for a new one without a look; that the browser opens, makes and deletes nothing by name under `kept`, and follows no link
  under `tmp`; that no path from a page's process makes `LocalFileReader` open something that is no regular file, and that its queue
  goes on after a stopped question, a closed page and a dead process; that the
  browser's end never waits without a bound for a child (`endEngine`).
- The port (patches 0009 to 0012): that no path reaches EGL or GLES with compositing off
  (`WebProcessMainThylacine` sets `ProcessCapabilities::canUseAcceleratedBuffers` to false, for its value is true until somebody
  says otherwise; `sharedDisplay()` asserts, `sharedDisplayIfExists()` answers null); that a child is
  waited for exactly once and never signalled after that, and that none can outlast its kills; that the child holds no descriptor that the launcher did not name;
  that `CAP_JIT` is held by the page's process alone; what `WKPagePaint` writes when sizes disagree.
- Writer-address residue beyond the scrubbed struct and array (compiler
  temporaries, the kernel's out-struct copy) and a `CAP_JIT` that is never
  dropped are recorded (Fable r1 F4); the answer is a kernel-emitted thunk
  and a drop after setup, after B-2e.

## Seams

The platform findings F3–F9 in `docs/browser-status.md` are this port's
seams, and by the operator's direction (2026-09-21) their kernel design is
a conversation first. B-2c carries three owned obligations (OPEN-BUGS
2026-10-08): the content process must run without `/proc` in its namespace
(`/proc/self/maps` shows the writer row to the target itself); the
kernel-emitted thunk and the `CAP_JIT` drop; and the Wasm cross-PE publish,
whose plan half closed at B-2e1 and whose BBQ and OMG half closed at B-2e3 on
B-2e2's kernel sync. B-2e3 also fixed the `ref.cast` that dropped its null
check with no fault handler and the exit stubs that crashed on a full pool
(both OPEN-BUGS 2026-10-13).

`File.lastModified` is unknown to a page's process. One slow file server holds up all local pages, for one thread reads them. Pages see the
fonts of `/lib/font` alone, not those in a user's own directory.

The reason `ExceededMemoryLimit` is a guess at one end: a process that crashes for another cause after its account came near the limit is called short of memory too, for the account has no word for "refused" alone.
Only allocated memory has a limit of a page's own; what servers and the kernel keep for it counts at the user's.

A browser that is killed leaves its temporary directory. Beside a store that is `tmp` in it, and the next browser that holds the store empties it. A browser
that keeps nothing has `/tmp/WebKit-XXXXXX` (mode 0700, on the disk) and holds the lock `lock` in it; the next one that keeps nothing deletes every such directory
of its user whose lock can be had (`clearAwayWhatWasLeft`), the lock file last (`clearAway`), so that a deletion that is cut short is taken up again. All of it takes two seconds at most (`longestClearing`): the window waits for it, and what may lie there is as much as a taken-over process has written. It deletes through
the open directory (`clearAwayIn`, by calls of the kernel: Pouch's `openat` takes no directory, and libc++'s `remove_all` goes by path there), for a network's process of the killed browser may still live. Until then it lies there, with what a private session wrote. The lock of the store covers `$HOME/lib/webkit` alone: a client that names directories of its own has to keep a second browser out of them.

## Caveats

- A local page has no store that outlives its process, and two processes with pages of one directory have two. A page that saves its user's work in local storage loses it with the tab. A store for each
  directory would need its name told to the network's process.
- Websites are apart from each other only as far as WebKit keeps them apart without site isolation: the frames of a page, and a page that another one has opened and may talk to, share its process whatever site they are from. The browser asks a page's
  process for the address of the page that has come, and holds it to that only where local files are concerned (`mayBeAddressOf`): a process that was taken over can name another website's address, in the address line too.
- While the next page of a tab is on its way in another process, the item that it takes over says what that process has written there, first of all
  `about:blank`. What the page that is still shown writes into it is passed over until the load has ended. If the load does not come the item is as it was.
- A Blob of a sandboxed frame of a website that is opened in a tab of another process does not load: its name does not say that it is no local page's.
- `build_sysroot` wipes `build/pouch/`, which holds the ICU and JSC objects
  ON PURPOSE (a static binary linked against the old `libc.a` must not
  survive a libc change) -- so with the chunk on, every Pouch patch costs a
  ~40 minute rebuild. That is the price of static linking, paid knowingly.
- The host has 8 GiB of RAM: `ninja -j5` for JSC; all of WebKit belongs on
  the remote builder.
- `tools/forage.sh webkit` widens an existing checkout's sparse cone with
  `sparse-checkout add`, never `set`, so a directory added by hand survives
  a re-forage.
- The patches carry numbers of the kernel's: call numbers, rights, and limits that they stay below. WebKit cannot
  include the kernel's headers, so `tools/check-webkit-numbers.py` compares them in every build. It was written when
  a program's 1024 handles had become 4096 and the patches still said 1024.
- The evidence for patch 0008 by itself is
  WebKit's own tests and ours on Linux over a stand-in for the calls (`tools/webkit-ipc.py`); `docs/BROWSER-IPC-DESIGN.md`
  section 12 lists what waits for B-5. What it has inside `ENABLE(IPC_TESTING_API)` was compiled by nothing: no
  build here turns that flag on.
- A long BBQ or OMG loop polls no trap, upstream too (the signal path of
  `VMTraps` handles JS only), so once they run the only way to stop one is to
  kill the process.
- The pool is 128 MiB ([[dec-2026-10-13-jit-region-128]]): above 96 MiB
  JSC refuses every compile that may fail (the optimizing tiers and, since
  B-2e3, the Wasm exit stubs), and an allocation that must succeed (a JS
  thunk, a lazy stub) crashes the process if the last 32 MiB fill.
- B-0 found three Pouch libc defects by running (0033, 0034, 0035); they
  are described where they live, in [[sub-pouch-thread]] and
  [[sub-pouch-seam]].

## Provenance
