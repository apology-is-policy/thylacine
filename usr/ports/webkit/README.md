# usr/ports/webkit -- WebKit for Thylacine (the Boosty arc, `docs/BROWSER-DESIGN.md`)

**B-0.** The source is NOT vendored: WebKit is about 13 GB. It lives in a sparse,
partial clone beside the other forks, pinned to a release tag; this directory carries the
patch series. Gather and build:

```
tools/forage.sh webkit                 # the sparse clone at the pin + this series; the ICU tarball
tools/build.sh jsc                     # ICU (host tools, then cross) + JavaScriptCore
tools/build.sh kernel --config ci --set CHUNK_WEBKIT=y   # ...and bake /webkit/jsc
tools/test-interactive.sh ls-jsc       # the device gate

tools/forage.sh engine                 # the whole of WebKit's Source, and the browser's libraries
tools/build.sh webkit                  # WebCore, WebKit2 and pagepaint: hours on a small machine
tools/test-interactive.sh ls-webkit    # after a kernel build with CHUNK_WEBKIT=y, which bakes what is staged
```

`CHUNK_WEBKIT` defaults OFF: on an 8-core / 8 GiB host ICU and JavaScriptCore took about 40 min
cold when first measured, and 5 min on 2026-12-25, with nothing beside them and ICU's host tools
already built. The pins live in
`tools/build-manifest.toml` (`[source.webkit]`, `[cache.icu4c]`) and are mirrored by
`WEBKIT_PIN` / `ICU_SHA256` in `tools/build.sh`; `tools/test-forage.sh` fails when they drift.

| | |
|---|---|
| Upstream | https://github.com/WebKit/WebKit.git |
| Pin | tag `webkitgtk-2.54.6` = `57bd049a46a7b7259b5c6af5acc9d4ac8322b752` (2026-12-23) |
| Checkout | `~/projects/webkit-thylacine` (branch `thylacine`), sparse cone: `Source/JavaScriptCore Source/WTF Source/bmalloc Source/cmake Tools/Scripts PerformanceTests/SunSpider/tests/sunspider-1.0.2 Source/WebCore/platform/unix Source/WebKit/Platform/IPC` |
| ICU | 78.3, `icu4c-78.3-sources.tgz`, sha256 `3a2e7a47604ba702f345878308e6fefeca612ee895cf4a5f222e7955fabfe0c0` |

Recreate the checkout by hand (what `tools/forage.sh webkit` does):

```
git clone --filter=blob:none --no-checkout --depth 1 --branch webkitgtk-2.54.6 \
    https://github.com/WebKit/WebKit.git ~/projects/webkit-thylacine
cd ~/projects/webkit-thylacine && git sparse-checkout init --cone
git sparse-checkout set Source/JavaScriptCore Source/WTF Source/bmalloc Source/cmake Tools/Scripts PerformanceTests/SunSpider/tests/sunspider-1.0.2 \
    Source/WebCore/platform/unix Source/WebKit/Platform/IPC
git checkout webkitgtk-2.54.6 && git checkout -b thylacine
git am /path/to/thylacine/usr/ports/webkit/patches/*.patch
```

What `build_icu` + `build_jsc` do, as first measured by hand:

1. ICU host build (`runConfigureICU MacOSX --disable-shared --enable-static ...`), then the
   cross build with `--host=aarch64-unknown-linux-musl --with-cross-build=<host dir>
   --with-data-packaging=static --disable-dyload`, CC/CXX = the fork clang, AR/RANLIB from
   the host LLVM. Put `--target=aarch64-thylacine` in CC itself: with it only in CFLAGS,
   ICU's dependency-generation steps compile for macOS.
2. `cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/Toolchain-aarch64-pouch-cxx.cmake
   -DTHYLACINE_EXTRA_ROOTS=<icu stage> -DPORT=JSCOnly -DENABLE_STATIC_JSC=ON -DENABLE_JIT=OFF
   -DENABLE_DFG_JIT=OFF -DENABLE_FTL_JIT=OFF -DENABLE_C_LOOP=OFF -DUSE_SYSTEM_MALLOC=ON
   -DENABLE_SAMPLING_PROFILER=OFF -DENABLE_REMOTE_INSPECTOR=OFF -DDEVELOPER_MODE=OFF
   -DUSE_LIBBACKTRACE=OFF -DENABLE_WEBASSEMBLY=ON -DUSE_SYSTEM_UNIFDEF=ON -DICU_ROOT=<icu stage>`
3. `ninja -j5 jsc` (the host has 8 GiB of RAM). Result: a 60 MB static `ET_EXEC`, no
   `PT_DYNAMIC`, no writable+executable segment.

What each patch changes, and why, is recorded in `docs/browser-status.md`.

| Patches | What | Built by |
|---|---|---|
| 0001 to 0006 | JavaScriptCore on Pouch, its collector's scan and its compilers | `jsc` |
| 0007 | WTF: the generic run loop also waits on file descriptors; the native calls for hyphae, offers and claims | `jsc` |
| 0008 | WebKit: connections, semaphores and shared memory over hyphae and waterholes (`docs/BROWSER-IPC-DESIGN.md` section 11) | `webkit` |
| 0009 | `PORT=Thylacine`: its options, WTF's and PAL's files | `webkit` |
| 0010 | WebCore: the conditions the port shares, keys, user agent, certificates | `webkit` |
| 0011 | WebKit2: one program for every process, input, `WKPagePaint`, the pasteboard | `webkit` |
| 0012 | `pagepaint`, the program that paints a page without a display | `webkit` |
