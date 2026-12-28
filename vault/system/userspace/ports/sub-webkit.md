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
updated: 2026-12-28
---
## Purpose

The WebKit port for Boosty, the Thylacine web browser
([[dec-2026-09-21-browser-engine-order]]: WebKit first, then Servo). It is
two programs from one source: `jsc`, JavaScriptCore alone (`PORT=JSCOnly`), and
`pagepaint`, WebCore and WebKit2 (`PORT=Thylacine`, B-5), which paints a page
without a display. Both are static, built against Pouch, libc++ and a cross-built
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
- Both children are born with no root, no capability and an empty environment. What they find is said in `ProcessStart.h` and
  nowhere else: the channel as descriptor 3, and words behind the arguments. A page's process has the pipe with the browser's word
  on compiling as 4 and the fonts' directory as 5. The network's has five directories, of which it makes its root: an empty tree as 4,
  `/net` as 5, the certificates as 6, one for temporary files as 7, and the stores as 8, which is absent when the browser keeps nothing.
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
- A client that is about to end calls `endEngine` (`EngineProgram.h`): a process without a root is killed with its parent at once, and the
  network's has to write first what websites stored. `keepNothing`, called before the first page, leaves no store on the disk.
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
compares the number with `POLL_FEW_NFDS`.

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
  Upstream has assertions there, which a release build does not make, and would end the client or fill its memory.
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
  Random numbers come from `getentropy` (`RandomDevice`).
- *Its fonts.* `WebProcessPool::platformInitializeWebProcess` sends the text of the files that the browser's fontconfig reads, the outermost first;
  `loadFonts` gives them to fontconfig from memory, takes the directory of descriptor 5 as its root (`SYS_CHROOT`, which leaves every refusal
  of a birth without a root in place) and adds what is in there name by name: fontconfig shortens `/` to an empty name, so a root cannot be a
  directory of fonts to it. The interval at which it looks for changed files is 0, for it would find none.
- *The network's process* makes its root before anything is opened (`NetworkProcessStart::enterRoot`): `SYS_CHROOT` to the empty tree that a bake lays at
  `/webkit/network`, and one `SYS_MOUNT` for each directory it was handed; then it closes them. The launcher opens all of them to walk from
  (`O_PATH`), for a file server lets nobody walk from a directory that is open for reading. The browser shows `$HOME/lib/webkit/kept` at `/webkit/store` in its own
  namespace too, so a path under it means the same to both.
- *Local files.* `LocalFileReader` is the browser's handler for the scheme `file`, put in place for each page by `WebPageProxy::platformInitialize`. A path has to be
  absolute, without a NUL and in its shortest form (`LocalPlace::plainPath`), and the process's `LocalPlace` has to hold it. It reads on the work queue "WebKit: local files",
  without waiting for a writer (`O_NONBLOCK`) and only what is a regular file. The questions of all pages wait in one queue: one file is read at a time, and none
  for a process to which more than 16 MB are sent and not received. A question weighs 2 KB and its address (`weightOf`), also when its path is
  refused; with more than 64 MB of them waiting the asker is ended. The page's process answers `AuxiliaryProcess::HasReceived` behind the content, also while it waits for a
  file itself (a synchronous request), and for a process that is gone the answer comes from the browser's own side; so what a page asks for lies on the disk
  until the page can take it. What waits is the address and the numbers of the frame that asked: header and body are let go of before the question is kept (`WebURLSchemeHandler::lighten`).
  A question that the page takes back is dropped. A file that is not there gives an error and no line in a log, for the name is
  the page's and a log goes to the user's terminal. `SecurityOrigin::canDisplay` does not compare the volumes of a local
  page and of what it shows, as in upstream's own sandbox: the page's process has no name for either file. A page shows what it may read there and cannot look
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
  load ends. A switch to a new process after an answer (`triggerBrowsingContextGroupSwitchForNavigation`) is for the site that the load asks for, and never for a local page (no test).
- *What goes by origin.* All local pages have the origin `file://`, and where WebKit compares sites everything without a host has one name (`nullOrigin`), an empty page as well. `keptAs` (`OwnOrigin.h`) makes the
  name under which something is kept: a website's stays, any other becomes `file://process N`, where N is the connection (in the network's process) or the process (in the browser), and no host has a space in it. The
  handlers of `NetworkStorageManager` that name an origin call themselves with that name; `isSiteAllowedForConnection`, which upstream asks everywhere (its check of sites is on by default), knows the
  process's own name and refuses the empty one, so a handler without `keptAs` (persistence, estimates, the private file system) refuses a local page. `originStorageManager` gives such an origin no path, which is upstream's way for a private session,
  and the quota for memory; it is let go of with the connection. `NetworkBroadcastChannelRegistry` leads from process to process for websites only, and only for a process that shows a page of that site
  (`mayUseChannel`); a shared worker, which would run in a process without a place, is refused to local pages (`requestSharedWorker`, the page hears `error`); `WebLockRegistryProxy` asks for locks under the process's name. Cookies need none of it: whoever has no host finds none. A cache in memory goes with the last page that uses it, a website's in a private session as well.
- *What stores keep in memory.* `NetworkStorageManager::quotaInMemory(top)` is one `OriginQuotaManager` for every origin below one top origin whose stores lie in the memory of the network's process: 64 MB. Its
  usage is the sum of `OriginStorageManager::memorySize()`, which asks the stores themselves: `StorageMap` (its size and 256 bytes a pair), `SQLiteMemoryIDBBackingStore` (pages times page size, and the files of Blobs;
  `auto_vacuum = FULL`, for else a database never gets smaller), `CacheStorageMemoryStore` (what a record really holds, whatever the page's process said: `SizeInMemory.h`). `mayKeepInMemory` answers at once and
  looks again after 4 MB or 64 grants; deleting is always granted; `setItem` asks it for every area that lies in memory, a website's session storage too. Upstream's quota counts files, of which these stores have none,
  and granted the whole amount again each time. Not counted: Blobs, the number of origins.
- *Whose stores a process may open.* `isSiteAllowedForConnection` compares with the sites that `prepareProcessForNavigation` has granted. Two edits keep that question whole: `WebPreferences::createWithLegacyDefaults`
  (what `WKPreferencesCreate` uses) keeps `BlockThirdParty`, so `localStorageArea` takes the partitioned namespace for a frame; and `canConnectionAccessSiteForWebStorage` has no exception for `AllowAll`. A frame's navigation
  grants nothing: without site isolation `receivedNavigationActionPolicyDecision` lets it go on before a process is chosen. Walks `stores-frames`, `stores-framed`, `pries`, `embeds` (both also from a local page); faults 106 and 107.
- *A website for a process.* `WebProcessProxy::hasGoneTo` asks the same list of sites, whose entries come from the browser alone, and `isOnlyFor(domain)` whether there is no other website in it. `mayTakePage` gives a
  process no second website, also when it has shown nothing yet and a server sends the load on, unless it is the asking one, its windows hold each other (`openedByDOMWithOpener`, `hasOpenedPage`) and the load is not the user's own;
  so neither the page's address nor an entry's last process decides. `mayBeThereAt` at the commit ends a process that names such a website as its page's address. `addressToBelieve` puts `about:blank` in the place of
  such an address everywhere else (start, redirect, changed address, a part of the page, `document.open`), and an unreachable address counts only with the browser's own substitute data. `mayHearOfOpener` keeps the
  opener's address from a process that may not know it. A question that comes under the number of the browser's own request but is about another website, or about a redirect before the first question, loses the number. Walks `poses`, `says-part-site`, `says-open-site`; faults 109, 110.
- *Service workers.* `mayRunWorkersOfSite` lets a living process have a site's workers when it has no `LocalPlace` and `isOnlyFor` the site; the page number that upstream takes for a hint is not looked at
  (`establishRemoteWorkerContextConnectionToNetworkProcess`), and `enableRemoteWorkers` asserts that there is no place. In the network's process `scheduleJobInServer` refuses a job that names a service worker's page, another connection or another process's client, and
  every top origin that is no website's. `WebSWServerConnection::{isOfThis, registrationForThis, workerForThis}` and `SWServerToContextConnection::workerOfThisSite` stand where upstream looks a registration, a worker or a job up by its number: the
  numbers are counters, and `FinishFetchingScriptInServer` took the script of any job.
- *What a body names.* `NetworkConnectionToWebProcess::resolveBlobReferences` asks `namesOnlyAllowedFiles` before it puts a Blob's bytes into the request, and so does `NetworkResourceLoader::startWithServiceWorker`, whose
  preload goes past `startNetworkLoad`.
- *What a page's process is told without asking.* `VisitedLinkStore::addVisitedLinkHashFromPage` takes nothing from a process whose `LocalPlace` is given: every page's process maps that table and can try any path
  in it. `VisitedLinkTableController` keeps the hashes of its own local pages (`m_visitedLocalPages`), which gives their links the colour of a visited one until the process ends. `webProcessDataStoreParameters`
  hands out no directory and no salt: the names lie below the home of the user. A website can still ask the table for other websites (a limit that the design names).
- *Where the history stands.* Upstream moves the list to an entry when the user goes there, before the entry's page has come, and leaves it there when that page never comes: the way forward then leads to the page that is
  there already, and the next page that opens takes that one out of the list. `WebBackForwardList` knows the entry of the page that is there (`itemOfPage`: written by `pageCame`, where a page without an item of its own takes the entry that its process has added (`m_itemToCome`), or the one that its process was given (`isGivenTo`), or else the place of the page that was there, and never the one where the list happens to stand; when the committed process adds an entry, and
  when the list goes to another entry of the same document) and goes back to it (`standAtPage`) when a page that was on its way ends without having come (`~ProvisionalPageProxy`, `didFailProvisionalLoadForFrameShared`),
  when the process of the page that is there ends (`resetStateAfterProcessExited`), and before that page adds an entry, goes on by itself (the head of `decidePolicyForNavigationAction`) or is loaded once more (`reload`). A page that is left for another one is kept under its own entry (`itemToLeave`), and
  what a frame in it does is written below that one (`backForwardSetChildItem`; no test). The page's process forgets the counts it had, as upstream has it at every change of the list (`didChangeBackForwardList`). A page that comes after all takes its entry with it: at a commit with a target the list goes there,
  unless its user has asked for something else since. When the page before it has gone on in itself meanwhile, the list has lost that entry, and it is put in anew behind where the list stands (`pageCame`; the navigation holds its entry for that, `m_targetItem`), unless it is closed to the process that came.
- *What an item keeps.* Two things that upstream loses, both felt by whoever goes back to a page that has to be loaded again. When the next page opens in another process,
  `FrameLoader` saves the main frame's forms and scroll place first (`saveDocumentAndScrollState`), as it does for a load of its own; upstream leaves that to the moment when the
  page is hidden. And when a frame goes on, the browser makes the new item out of the one before and of what the frame says (`completeFrameStateForNavigation`), while the
  other frames of the page went on writing into the item before: `takeOtherFramesAlong` (`HistoryController`) gives their items the number of the new one, so that `history.state`,
  the scroll place and the words in forms are found in the item that the user comes back to. Known and left: the two items share one number of the main frame's
  (`frameItemID`), and the back/forward cache asks for that number alone, so going back past both shows the kept page with its frame where it was last.
- *Files and the network's process.* `NetworkConnectionToWebProcess::namesOnlyAllowedFiles` looks at the address of a request and at every file in its
  body: a `file:` address is never allowed, a file only when the browser passed it with the connection (`pathsForNetworkProcess`: what the user chose).
  `NetworkResourceLoader::startNetworkLoad` lets a load fail; a ping, a download and a load that becomes one are a `MESSAGE_CHECK`, which ends the process.
  A Blob of a local page is loaded by the process that registered it and by no other (`isLocalBlobOfAnother`; the load fails, nobody is ended). The same is asked before another Blob is made of it, whole, a piece or a part, before it goes along in a request, a database or under a second name, and before anybody hears its size or its kind. A name is given once (`isBlobNameFree`: neither this connection nor the registry has it, and it has no fragment, because the registry looks a name up without one; whoever asks for a name that is taken is passed over), and it is
  noted only when the registry really has a Blob under it afterwards (`noteBlob`). Only the process that registered it, or that holds the Blob, may let go of it (`leaveBlobName`): upstream takes that from anybody who knows the name. A download asks
  the same question before it leaves the connection (`toOwnBlob`: another's Blob becomes the empty address `blob:null/`). A page that takes a name back while its frame is on the way to it still has its Blob (`m_ownBlobs`, `m_blobsInUse`). The name begins `blob:null/`, as does one of a frame that a website keeps
  apart, so the rule holds for those too. Upstream asks only for which top site the Blob was made, which is the word of the process that registers it, and every local page is the same there: a file of no host. A page that shows a
  Blob in a frame asks for its name again out of the history when it comes back in a new process, and the name is free by then.
  A file for a Blob is asked for whatever the setting `BlobFileAccessEnforcementEnabled` says (upstream has it on for Apple's ports), a picture that a local page asks for on its way
  out is an error and no reason to end anybody, and curl itself speaks `http` and `https` only.
  Upstream asks its list for Blobs alone and leaves the rest to a sandbox; and its list never matches an allowed directory, for it keeps "/a/b/" and climbs over "/a/b".
- *On a Linux host* the two make their roots by themselves (`LinuxStandIns.cpp`: a user namespace, for a page's process an empty directory, for the network's
  a mount namespace with an empty tree and binds), so the tests see what is still opened by name. There `takentest.sh` speaks as a process that was taken over (built with `ENABLE_IPC_TESTING_API`, which `ProcessStart.h`
  makes an error on Thylacine), `walktest.sh` has a browser without a window (`walktest.cpp`) go back and forth, reload, lose and restore pages with honest and with taken-over websites,
  an engine with `WEBKIT_TELLS` writes down every message to a page's process without a place that holds an address of a local file or the words that the tests keep in local pages, or that lets an honest page speak of another's load, and the test wants none; `stores.html` says what it finds in each store and by whom;
  `littertest.sh` leaves a directory as a killed browser may leave it (2,500 names, links that lead out, 300 directories one in the other) and looks at what the next browser takes away,
  `plantedtest.sh` takes the walls back one by one for all three (`plant.py`; `--taken` passes over invalid messages, so that nobody is ended there: the tests show the refusal), and
  `placetest.sh` asks `LocalPlace` with a table of addresses.
- *Form controls and scrollbars* are Adwaita's, which WebKit draws itself. The corner between two scrollbars is painted only where
  there is one (upstream painted its border into the first point of every page with one scrollbar).
- *Files.* Certificates come from `/etc/ssl/certs/ca-certificates.crt`, website data goes under `$HOME/lib/webkit` and,
  without a home, nowhere (an empty path is no directory for its users). `lib/webkit` is made with mode 0700, because the files under
  it have the modes of any file; one that stands there already keeps its mode. It holds `lock`, `own` (what the browser itself opens and empties, `websql` at every start), `kept`
  (the network's: `isOfNetworkProcess` names its stores, and whatever it does not name is the browser's) and `tmp`. Cookies lie in `kept/data/cookies/cookies.db`
  (`defaultCookieStorageFile`, which upstream has for Cocoa alone); a session without a file keeps them in memory.
  Fonts come through fontconfig from `/lib/font`.
- *What a page may take* (patch 0015). Each page's process is born in a memory account of its own below the browser's (`ProcessLauncherThylacine`, `posix_spawnattr_setaccount_np`), which may hold 512 MB or a quarter of what
  the user's programs may use together, whichever is less; without an account no page's process starts. `memoryFootprint()` is what that account has used, and `computeAvailableMemory()` its limit, so that WebKit's caches and the collector take their size from it.
  `MemoryPressureHandler` gives back what it can at half and at three quarters of the limit (its own look, every 30 s) and whenever the kernel says that less than an eighth or a thirty-second is left (`MemoryAccount::watch`, a descriptor in the run loop); it rests at least 5 s,
  and twenty times as long as the work took. A page's process that is still at its own limit after that ends itself, and the browser is told that it was the memory: a level that the browser has not read yet when the process ends (`ProcessLauncher::wasShortOfMemory`)
  makes the reason `ExceededMemoryLimit`. An undo list holds 1000 steps. Whoever makes an account below its own can be read by no debugger from then on.
- *Workers without a page* (patch 0015). A worker runs in the process of a page of its site; where there is none that may run it, the engine makes a process for workers (`WebProcessProxy::isForWorkers`), which never gets a page and
  has a quarter of a page's memory. There are four at most (`WebProcessPool::hasPlaceForWorkers`), and a place stays taken for 10 s after its process has ended: the network's process asks for a new one at once, so workers that end theirs each time would have no end of them.
  Whoever finds no place is not answered, for an answer without a connection makes the network's process ask again at once; `answerWaitingWorkers` answers all of them once a second, and whoever still needs one asks again.
- *The clipboard* (patch 0015, `PageClipboard`) is the browser's. A page's process reads what the browser gave it for one paste of its user, until it has handled that key or command, and nothing at any other time; it writes only within 5 s after
  its user's own key, press or command (`WKPageUserActs`), 4 MB at most. How often others copy is not told (`changeCountFor` counts the process's own). Markup and a site's own data go along only when the text is still what a page of this browser copied last, and a site's own data to the same site only.
  `navigator.clipboard.readText()` and `execCommand('paste')` stay refused. The files that GTK and WPE share for it replace the empty ones of the smaller ports; no message carries a file's name.
- *Files that come and go* (patch 0015). A load that becomes a file is handed to the network's process by the page's, which waits until that is written (`WebFrame::convertMainResourceLoadToDownload`): the browser ends a page's process that has nothing left to load. A download is asked of the client first (`WKDownloadSetTaker`); the network's process writes it into the one directory that it shares with the browser. A file for a page is copied there by the client (`WKFilesCopyDirectory`), and the page gets the
  copy's name as the network's process has it. A page's process keeps the paths that were chosen in it (`pathsGivenToThisProcess` in `FileInputType.cpp`) and takes no other out of the saved words of a form: the network's process ends whoever names a file
  that it was not given, and a page would end again at each reload.
- *A form takes its files along* (patch 0015). The page of another website has a process of its own, which the user gave nothing. `WebPageProxy::letNameFilesOf` lets whoever gets the
  load name the files in its body: the same process before the answer to its question, another one before its load, and in both cases the load waits until the network's process has heard
  it. The process that asks must have been given each of them (`decidePolicyForNavigationAction`, a `MESSAGE_CHECK`). `m_filesOfForms` remembers which file went to which site from
  this page, the last thousand; `mayNameAgain` lets the same file go to the same site once more, and only for a load of an entry of the history, before which the client has asked its user.
- *Dragging* (patch 0015, `PageDrag`, `WKPageDragThylacine.h`). The page's process keeps what is dragged (`WebPage::keepDragged`) and hears only places (`DragInPage`): one at a time, and after its answer the last one. An element is told first
  that the drag has entered it and says only at the next event whether it takes anything, so the browser asks again every 150 ms while the pointer rests over the page (`PageDrag::askAgain`). The browser gets a picture of at most a million points, with four bytes for each (the page's process says how many, and whoever paints it reads four), and
  whether the page would take it. A drop asks the page once more whether somebody takes it at that place, twice when the place has only just been entered, and only then drops (`WebPage::dragInPage`); a link that is dropped loads nothing. Whoever began it hears the end of it in every case (`dragEnded`).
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
- *The disk cache keeps every body in its record.* `shouldStoreBodyAsBlob` says no here: elsewhere a large body is a file of its own
  that its records share by hard links and that is filled through a shared map, and the C library has neither. What a database keeps
  beside itself is copied where upstream would link it (`hardLinkOrCopyFile`). No call tells a program how much room a disk has, so the
  cache takes the smallest size that upstream has for a browser, 100 MB, and counts the sizes of its files as they are.
- *Answers from the cache alone.* `NetworkDataTaskCurl::resume` refuses a request with the policy `ReturnCacheDataDontLoad`: the loader has asked the
  cache by then. A page asks so with `only-if-cached`, and the engine itself on the way back to a page that a form had sent for: it learns
  from the refusal that the form would be sent again, and loads once more as `NavigationType::FormResubmitted`, which the client may refuse.
  Upstream leaves this to Apple's library; the other ports send the form again without a word.
- *A service worker's script* of a page of memory or more is written with `write`, checked and mapped privately (`mapToFile`, WTF), and one that did
  not get written whole is deleted. Upstream fills the file through a shared map, which the C library refuses: the worker was gone at the next start.
- *Databases in memory* (all of them without a home, and those of other sites' frames always) have a directory of their own for
  what they keep in files: `SQLiteIDBBackingStore::addRecord` makes it in `/tmp` at the first Blob, `~SQLiteMemoryIDBBackingStore`
  deletes it, and `NetworkProcess::didClose` closes the storage behind its last sync, so that the destructor runs. An empty path would be the directory the program was started in, for every site. A private session refuses Blobs in databases (upstream's rule, webkit.org/b/156347).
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
killed the next has to find everything. A page that is not there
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
- The birth of the two children (patch 0013): what else they hold than `ProcessStart.h` says (`mycelium-probe` in the engine's place lists it), and what the network's process reaches from the root it made;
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
- Websites are apart from each other only as far as upstream keeps them apart without its site isolation: the frames of a page, and a page that another one has opened and may talk to, share its process whatever site they are from. The browser asks a page's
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
