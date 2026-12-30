# usr/ports/llvm — the Clade LLVM port (the durable Thylacine delta)

The Clade arc (`docs/LLVM-DESIGN.md`) builds a real `aarch64-thylacine` LLVM
toolchain (clang + lld) from upstream LLVM plus a **small, enumerable delta** —
the §4 "vendoring policy" shape. This directory is that delta's durable,
version-controlled home: the patches here are the *only* Thylacine-authored LLVM
source, and they live in the (mirrored) Thylacine repo so the work survives the
loss of any single machine.

## The pin

Upstream base: **`llvmorg-22.1.8`** (host brew is 22.1.x — same major; F2 pins to
the host major). The patches apply cleanly on that tag.

## The fork vs. these patches

Day-to-day iteration happens in a full local clone at
`~/projects/llvm-thylacine` (branch `thylacine`) — the `$LLVMFORK` the build
recipes point at, analogous to the Go arc's `$GOFORK`. That clone is **never
pushed**: its `origin` is the read-only upstream `llvm/llvm-project`, and a push
of the whole tree would be a ~291 MB near-duplicate of upstream (a shallow
clone's pack) for the sake of ~40 KB of actual change — GitHub is the wrong home
for it. **These patches are the durable form.** The fork is reconstructable from
them at any time; they are not reconstructable from a lost fork.

## Reconstruct the fork from these patches

```bash
git clone --depth 1 --branch llvmorg-22.1.8 \
    https://github.com/llvm/llvm-project.git ~/projects/llvm-thylacine
cd ~/projects/llvm-thylacine
git config user.email you@example.com && git config user.name you
git am <thylacine-repo>/usr/ports/llvm/patches/*.patch
# then build the host fork clang (the cross-compiler):
cmake -G Ninja -S llvm -B build -DCMAKE_BUILD_TYPE=Release \
    -DLLVM_ENABLE_PROJECTS='clang;lld' -DLLVM_TARGETS_TO_BUILD=AArch64 \
    -DLLVM_ENABLE_{ZLIB,ZSTD,LIBXML2,TERMINFO,LIBEDIT,CURL,HTTPLIB,LIBPFM}=OFF
ninja -C build clang lld clang-resource-headers llvm-tblgen clang-tblgen
```

## Build the device toolchain

With the fork clang built, `tools/build.sh`:

- `build_clade` (`tools/build.sh clade`) — cross-builds the static
  `aarch64-thylacine` clang+lld multicall (`bin/llvm`) against the pouch sysroot,
  linked through the CL-3 Thylacine ToolChain. On a small-RAM host this is a long
  build; the GCP-VM path (`scratchpad`-staged `clade-vm-build.sh`) offloads it.
- `stage_clade` (`tools/build.sh stage-clade`) — assembles `build/clade/stage/`
  (`bin/{clang++,ld.lld}` copies + resource headers + sysroot).
- `THYLACINE_BAKE_CLADE=1 tools/build.sh all` — bakes `/clade` into the pool.

## The patches

- `0001` — CL-3: a real `Triple::Thylacine` + `ThylacineTargetInfo` + a
  Fuchsia-templated `Thylacine` clang ToolChain (ld.lld default, static/non-PIE),
  so `--target=aarch64-thylacine` resolves a real OS, not "unknown".
- `0002` — CL-3b: libc++abi's `__cxa_thread_atexit` recognizes `__thylacine__`
  (retires the CL-2 surgical `-D__linux__`; eliminates the int32/int64 ODR split).
- `0003` — CL-3b: libc++abi's `__cxa_guard` uses `pthread_self()` for the thread
  id (not `syscall(SYS_gettid)`, which is the ENOSYS sentinel on pouch → the
  concurrent-static-init false-abort).
- `0004` — CL-4: the Support-layer port — `getMainExecutable` via argv[0],
  `bit.h`'s `<endian.h>` arm, and `is_local`'s non-BSD-fallback, all for
  `__thylacine__` (the `__linux__`-family branches Thylacine falls through).
- `0005` — CL-4b: `getMainExecutable` returns an absolute argv0 directly.
  Thylacine has no `/proc/self/exe` and `realpath` fails, so the generic path
  returned `""` and clang's `InstalledDir` was empty — it could then find
  neither its resource dir nor `ld.lld`.
- `0006` — CL-4c: prepend the multicall tool name only when the exec path needs
  it. `PrependArg` tells a sub-invocation which tool of the `bin/llvm` multicall
  to become; clang set it whenever `NeedsPrependArg || CanonicalPrefixes`, and
  CanonicalPrefixes defaults on. That is harmless when the install uses
  *symlinks* (canonicalisation resolves `bin/clang++` back to `bin/llvm`, so the
  child genuinely needs the name), but wrong for a plain **copy** — or on a
  target where `getMainExecutable` cannot canonicalise at all and returns argv0.
  There the exec path already names the tool, and prepending shifts `-cc1` to
  argv[2]: the cc1 child fails `clang_main`'s `Args[1] == "-cc1"` test, re-enters
  as a *driver*, and rejects `-cc1` as an unknown argument (the integrated path
  breaks identically — `ExecuteCC1Tool` reads `ArgV[1]` too). Thylacine is both
  cases at once: no symlinks, so `/clade/bin/clang++` is a copy, and no
  `/proc/self/exe`. Upstream-shaped — it fixes copy-based multicall installs on
  Linux too.
- `0007` — CL-7b: an ORC `MemoryMapper` over the dual-mapped code Burrow (I-42):
  a writer alias and an exec alias of one region, because no mapping here can
  change its protection afterwards.
- `0008`, `0009` — CL-7b-2: a table of process symbols for LLJIT, whose usual way
  to them is `dlopen(NULL)`, which a static binary has not; the unwinder's
  register and deregister pair is in it.
- `0010`, `0011` — CL-7b-2: the three facts about the unwinder are stated, not
  probed for: the probe links a program, and the cross configure has no libunwind
  on its link line.
- `0012`, `0013`, `0014` — CL-7b-2: a reservation the mapper does not know is a
  loud error in a release build too, `initialize()` no longer makes one up, and the
  trace lines print only with `THYLA_JIT_TRACE` set.
- `0015` — B-1d: the driver's three link shapes: static non-PIE (the default),
  `-shared`, and `-pie` with `/lib/libc.so`; `-static-pie` is refused. The
  sysroot's `libc.so` and every dynamic program need it. Only the host compiler was
  built with it so far: the device toolchain in `/clade` is of `0001` to `0014`.
- `0016` to `0019` — B-5: two calls of `std::filesystem` that failed on every use.
  `copy_file` asked for `sendfile`, which answers `ENOSYS`; it reads and writes in a
  loop of its own now, which looks at every result (`0018`: the streams, which `0016`
  chose, say that a copy onto a full disk has succeeded), at the close too, where a mount that
  writes behind says it first (`0019`); `tools/test-libcxx-copy.py` asks all of it.
  `remove_all` went by names relative to an open directory, which the C library refuses
  with `ENOTSUP`; it goes by whole paths now, as upstream has it for a system without
  those calls. All four touch the C++ runtime alone, so the
  compiler of `0001` to `0015` is still this tree's (`fork_compiler_ok`,
  `RUNTIME_SOURCES` in `tools/build.sh`).

## Refresh (when the fork changes)

```bash
git -C ~/projects/llvm-thylacine format-patch --quiet llvmorg-22.1.8..HEAD \
    -o <thylacine-repo>/usr/ports/llvm/patches
```

Then look whether the series makes the fork's tree. Nothing else notices a commit that
was never written out: the compiler on this machine has it, and one built from this
directory has not.

```bash
cd ~/projects/llvm-thylacine && export GIT_INDEX_FILE=$(mktemp -u)
git read-tree llvmorg-22.1.8
for p in <thylacine-repo>/usr/ports/llvm/patches/*.patch; do git apply --cached "$p"; done
[ "$(git write-tree)" = "$(git rev-parse 'HEAD^{tree}')" ] && echo same; unset GIT_INDEX_FILE
```
