# usr/ports/webkit -- WebKit for Thylacine (the Boosty arc, `docs/BROWSER-DESIGN.md`)

**B-0.** The source is NOT vendored: WebKit is about 13 GB. It lives in a sparse,
partial clone beside the other forks, pinned to a release tag; this directory carries the
patch series. Gather and build:

```
tools/forage.sh webkit                 # the sparse clone at the pin + this series; the ICU tarball
tools/build.sh jsc                     # ICU (host tools, then cross) + JavaScriptCore; nothing if the staged one is this tree's
tools/build.sh kernel --config ci --set CHUNK_WEBKIT=y   # ...and bake /webkit/jsc
tools/test-interactive.sh ls-jsc       # the device gate

tools/forage.sh engine                 # the whole of WebKit's Source, and the browser's libraries
tools/build.sh webkit                  # WebCore, WebKit2 and the browser (usr/boosty): hours on a small machine
tools/test-interactive.sh ls-webkit    # after a kernel build with CHUNK_WEBKIT=y, which bakes what is staged
```

### The same port on Linux

`PORT=Thylacine` also builds for the ARM Linux host that builds it (Debian or Ubuntu with clang, and the distribution's
harfbuzz, ICU, png, jpeg, webp, xml2, sqlite, freetype, fontconfig, curl, psl and OpenSSL). It is a way to look at a
page, and to ask what no page can ask on the device; it is not a check of the device.
A page's process gives up its root there by a user namespace, which Ubuntu refuses to unprivileged programs until
`sysctl kernel.apparmor_restrict_unprivileged_userns=0`; it says so when it could not.

```
sed -i '/HyphaCalls/d' "$WEBKITFORK/Source/WTF/wtf/PlatformThylacine.cmake"    # the system calls that Linux has not
cmake -S "$WEBKITFORK" -B b -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld \
      -DCMAKE_BUILD_TYPE=Release -DPORT=Thylacine -DDEVELOPER_MODE=OFF -DENABLE_WEBKIT=WEBKIT_ON -DENABLE_TOOLS=WEBKIT_ON
ninja -C b PagePaint && b/bin/pagepaint "file://$PWD/tests/page.html" page.png 1024 768 60
TRUST=1 bash tests/linux/keeptest.sh "$PWD/b/bin/pagepaint" keep    # KEEP ok|RED, ends with KEEP END
bash tests/linux/storetest.sh "$PWD/b" "$PWD/tests/linux/storetest.cpp" "$PWD/store"    # STORE ok|RED, ends with STORE END
bash tests/linux/helperexit.sh "$PWD/b" "$PWD/helperexit"    # HELPER ok|RED
```

`keeptest.sh` runs the program again and again over one home: what a page leaves is found again, by one browser at a time, and
which cookie goes where, over a test server with several names (`sites.html`, `keepserve.py`). With `TRUST=1` it makes
the machine trust the server's certificate and writes names into `/etc/hosts`: for a machine that is thrown away. `storetest.cpp`
asks the engine's cookie store and its list of https hosts directly.
`helperexit.sh` links a test helper to the same engine. A rejected startup runs its exit handler.
A successful run reaches platform finalization and exits without calling the handler.

`bash tests/linux/confinetest.sh "$PWD/b/bin/pagepaint" born` looks at the engine's processes from outside while a page goes on: what each
has for a root, an environment and descriptors, what becomes of a child's words, and which local files a page reads.

`takentest.sh` asks what a process of the engine gets when somebody else has taken it over. `taken.html` sends its process's messages by itself, with
another file's name in the place of the one that was there; the network's process is spoken for by links in its two directories. This wants a build
with WebKit's testing interface for messages, which no build for Thylacine may have (`ProcessStart.h` stops one). `plant.py` puts a switch into the
tree that takes a wall back, one for each number, and `plantedtest.sh` wants each question to be answered then: a wall whose loss nobody sees is not tested.
With `--taken` the engine passes over a message that is not right and ends nobody for it (`ignoreInvalidMessageForTesting`), so these tests show what
is refused, not that whoever asked is ended. A deed whose right answer is that nothing happens has a control beside it, the same forgery with a
harmless address, and that one has to come about: `turns` for `goes`, `pinged` for `pings`. A navigation is forged behind a redirect: such a message also
names the address that it began with, and that stays honest. It is sent with every address in it forged, and then with one of them honest at a time.
`littertest.sh` leaves what a killed browser may leave in its directory of temporary files, and looks at what the next one makes of it. Nothing else of the
engine may run beside it. `placetest.sh` asks the rule behind most of the walls (`LocalPlace`) directly, with a table of addresses, and each of its lines taken back.

```
cmake b -DCMAKE_CXX_FLAGS=-DENABLE_IPC_TESTING_API=1 && ninja -C b PagePaint
bash tests/linux/takentest.sh "$PWD/b/bin/pagepaint" taken      # TAKEN ok|RED, ends with TAKEN END
bash tests/linux/littertest.sh "$PWD/b/bin/pagepaint" litter    # LITTER ok|RED, ends with LITTER END
bash tests/linux/placetest.sh "$PWD/b" "$WEBKITFORK" place        # PLACE ok|RED, ends with PLACE END
python3 tests/linux/plant.py "$WEBKITFORK" && ninja -C b PagePaint && bash tests/linux/plantedtest.sh "$PWD/b/bin/pagepaint" planted    # PLANTED END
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
| Checkout | `~/projects/webkit-thylacine` (branch `thylacine`), sparse cone: the directories that the key `sparse` of `[source.webkit]` names; `tools/forage.sh engine` adds those of `whole` |
| ICU | 78.3, `icu4c-78.3-sources.tgz`, sha256 `3a2e7a47604ba702f345878308e6fefeca612ee895cf4a5f222e7955fabfe0c0` |

Recreate the checkout by hand (what `tools/forage.sh webkit` does):

```
git clone --filter=blob:none --no-checkout --depth 1 --branch webkitgtk-2.54.6 \
    https://github.com/WebKit/WebKit.git ~/projects/webkit-thylacine
cd ~/projects/webkit-thylacine && git sparse-checkout init --cone
git sparse-checkout set $(sed -n 's/^sparse *= *"\(.*\)"/\1/p' /path/to/thylacine/tools/build-manifest.toml)   # [source.webkit]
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
| 0013 | confined page and network processes with separate roots and no inherited environment or terminal. The browser reads local pages itself | `webkit` |
| 0014 | what a window asks of the port: keys, the pointer, the wheel, text selected by mouse, the caret, the controls' font; the target `Boosty` (its source is `usr/boosty`) | `webkit` |
| 0015 | what one tab may take, and what goes in and out of a page: a memory account for each page's process, memory pressure, the clipboard, downloads, files for a page, `<select>` lists, words in a page | `webkit` |
| 0016 | a count of the history and outstanding loads of a page for the paper screen | `webkit` |
| 0017 | page and network helpers finish explicitly before exiting with workers still present | `webkit` |
| 0018 | turn off Alt-Svc and remove the previous cache files from a locked store | `webkit` |
| 0019 | share curl admission across HTTP and WebSockets and keep places for a user navigation | `webkit` |
| 0020 | hold a worker response stream until the fetch or download decision and send bounded pieces | `webkit` |
| 0021 | open WebSockets concurrently and poll connected streams on the same thread | `webkit` |
| 0022 | bound WebSocket closing and let the last frame drain | `webkit` |
| 0023 | keep the service worker through the save decision and transfer | `webkit` |
| 0024 | pause asynchronous HTTP delivery behind a busy page or a pending worker save and keep synchronous loads moving | `webkit` |
| 0025 | wait for the file writer or page before reading more service worker data | `webkit` |
| 0026 | deliver buffered fetch bytes when a reader resumes on an open response | `webkit` |
