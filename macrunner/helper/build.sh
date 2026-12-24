#!/usr/bin/env bash
# Build the Mac app's hidden helper: our QEMU as an XPC service, with the libraries it needs beside it
# (docs/MAC-RUNNER.md 4.1, 4.6). Everything comes from what `sources` pins and the patches in
# ../*-patches, and is built for macOS 15, whatever this Mac runs: a library from Homebrew is built for
# the macOS it was installed on, and an app that carries it starts on no older one.
#
# usage: build.sh [--fetch-only]
#   THYLACINE_MACRUNNER_BUILD   where everything goes (default <repo>/build/macrunner); a directory
#                               that exists and was not made by this script is refused
#   THYLACINE_MACRUNNER_JOBS    compile jobs (default 6)
# Needs python3, ninja, cmake and pkg-config on PATH, and Apple's command line tools. Leaves:
#   helper/thylacine-vmm.xpc    the service, signed ad hoc, checked by ../check-macho.py
#   helper/qemu-system-aarch64  the same QEMU as a plain program, for tools/run-vm.sh
#   helper/*.dSYM               debugging symbols, not shipped
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
JOBS=${THYLACINE_MACRUNNER_JOBS:-6}
export MACOSX_DEPLOYMENT_TARGET=15.0

die() { echo "build.sh: $*" >&2; exit 1; }
say() { echo "==> $*"; }
[ "$(uname -sm)" = "Darwin arm64" ] || die "this builds on an Apple silicon Mac only"

# This script clears directories inside $OUT, so $OUT has to be one it made.
OUT=${THYLACINE_MACRUNNER_BUILD:-$REPO/build/macrunner}
MARK=.made-by-macrunner-helper-build
if [ -e "$OUT" ] && [ ! -f "$OUT/$MARK" ] && [ -n "$(ls -A "$OUT")" ]; then
    die "$OUT exists and is not a build directory of this script"
fi
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd -P); : > "$OUT/$MARK"
case "$OUT" in *[[:space:]]*) die "the build directory's path has a space in it: $OUT" ;; esac
mkdir -p "$OUT/dl" "$OUT/src" "$OUT/log" "$OUT/key"
# What the programs and libraries believe their prefix is: they look there for loadable modules and
# configuration, so it is a directory only root can fill and macOS keeps empty. Installs go to $ROOT.
PREFIX=/var/empty/thylacine-vmm
ROOT=$OUT/root

sha() { shasum -a 256 "$1" | cut -d' ' -f1; }

# checkout <name> <commit> <url> <path>...: those paths of that commit, as files, in $OUT/dl. Git asks
# the server for nothing else, and WebKit's whole tree is some 400,000 files.
checkout() {
    local at=$OUT/dl/$1-$2 commit=$2 url=$3; shift 3
    say "fetching ${at##*/}"
    rm -rf "${at:?}.part"
    git init -q "$at.part"
    git -C "$at.part" config remote.origin.url "$url"
    git -C "$at.part" config remote.origin.promisor true
    git -C "$at.part" config remote.origin.partialclonefilter tree:0
    printf '%s\n' "$@" | git -C "$at.part" sparse-checkout set --no-cone --stdin
    git -C "$at.part" fetch -q --depth 1 --filter=tree:0 origin "$commit"
    git -C "$at.part" checkout -q --detach "$commit"
    rm -rf "${at:?}.part/.git"
    mv "$at.part" "$at"
}

while read -r name file want url rest; do
    case "$name" in ''|'#'*) continue ;; esac
    if [ "$name" = tree ]; then # <file> is its name here, and <want> the commit
        read -r id url rest <<< "$url $rest"
        read -r -a paths <<< "$rest"
        [ -d "$OUT/dl/$file-$want" ] || checkout "$file" "$want" "$url" "${paths[@]}" < /dev/null
        got=$(python3 "$HERE/git-tree.py" "$OUT/dl/$file-$want")
        [ "$got" = "$id" ] || die "$file-$want is not what 'sources' pins: tree $got"
        continue
    fi
    if [ ! -f "$OUT/dl/$file" ]; then
        say "fetching $file"
        curl -fsSL --retry 2 -o "$OUT/dl/$file.part" "$url"
        mv "$OUT/dl/$file.part" "$OUT/dl/$file"
    fi
    got=$(sha "$OUT/dl/$file")
    [ "$got" = "$want" ] || die "$file is not what 'sources' pins: sha256 $got"
done < "$HERE/sources"
[ "${1:-}" != --fetch-only ] || exit 0

pin() { awk -v n="$1" -v f="$2" '$1 == n { print $f; exit }' "$HERE/sources"; }
commit() { awk -v n="$1" '$1 == "tree" && $2 == n { print $3; exit }' "$HERE/sources"; }
# series <name>: the patches for it, in order. sums <name>: the same as one line of hashes.
series() { find "$HERE/../$1-patches" -name '[0-9]*.patch' 2>/dev/null | sort; }
sums() { series "$1" | while read -r p; do sha "$p"; done | tr '\n' ' '; }
# unpack <name>: a fresh $OUT/src/<name>, whatever the tarball calls its directory, with our patches in it.
unpack() {
    local p
    rm -rf "${OUT:?}/src/${1:?}"
    if [ -n "$(commit "$1")" ]; then
        cp -cR "$OUT/dl/$1-$(commit "$1")" "$OUT/src/$1"
    else
        mkdir -p "$OUT/src/$1"
        tar xf "$OUT/dl/$(pin "$1" 2)" -C "$OUT/src/$1" --strip-components 1 --exclude '*/roms/*'
    fi
    # -F0: a hunk that no longer finds its own lines is a patch to look at, not one to place by guess.
    for p in $(series "$1"); do logged patch -d "$OUT/src/$1" -p1 -F0 -i "$p"; done
}

# The toolchain by its real path: the /usr/bin shims add /usr/local/include and /usr/local/lib.
CC=$(xcrun -f clang); SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
export CC SDKROOT OBJC=$CC CXX=$CC++
TOOLS="$("$CC" --version | head -1); SDK $(xcrun --sdk macosx --show-sdk-version); for macOS $MACOSX_DEPLOYMENT_TARGET"

# Only these are found on PATH besides the system's: whatever else Homebrew has does not get in.
BIN=$OUT/tools/bin
PY=$(command -v python3) || die "python3 is not on PATH"
NINJA=$(command -v ninja) || die "ninja is not on PATH"
CMAKE=$(command -v cmake) || die "cmake is not on PATH"
PKG=$(command -v pkg-config) || die "pkg-config is not on PATH"

# step <name> <what it is made from>: whether <name> has to be built. A step that is built makes all
# after it stale, because they are built against it.
stale=
step() {
    local key
    key=$({ echo "$TOOLS"; echo "$2"; sha "$HERE/build.sh"; } | shasum -a 256 | cut -d' ' -f1)
    if [ -z "$stale" ] && [ "$(cat "$OUT/key/$1" 2>/dev/null)" = "$key" ]; then return 1; fi
    stale=1; rm -f "${OUT:?}/key/$1"; KEY=$key; STEP=$1; T0=$(date +%s)
    say "$1"
}
built() { echo "$KEY" > "$OUT/key/$STEP"; say "$STEP: built in $(( $(date +%s) - T0 )) s"; }
logged() { "$@" >> "$OUT/log/$STEP.log" 2>&1 || { tail -25 "$OUT/log/$STEP.log" >&2; die "$STEP failed; the whole log is $OUT/log/$STEP.log"; }; }

wheels=$(awk -v d="$OUT/dl" '$1 == "wheel" { print d "/" $2 }' "$HERE/sources")
if step tools "$(pin qemu 3) $(pin pyyaml 3) $(awk '$1 == "wheel" { print $3 }' "$HERE/sources") $PY"; then
    : > "$OUT/log/tools.log"
    unpack qemu
    unpack pyyaml
    rm -rf "${OUT:?}/tools" "${OUT:?}/root"
    logged "$PY" -m venv "$OUT/tools"
    logged "$BIN/python3" -m pip install --no-index "$OUT"/src/qemu/python/wheels/meson-*.whl $wheels
    ln -s "$NINJA" "$BIN/ninja"
    ln -s "$PKG" "$BIN/pkg-config"
    # virglrenderer makes its table of formats with it. It needs no building: the part in C is optional.
    ln -s "$OUT/src/pyyaml/lib/yaml" "$("$BIN/python3" -c 'import site; print(site.getsitepackages()[0])')/yaml"
    # The system's libffi, for glib: its header is in the SDK, but no .pc file names it.
    mkdir -p "$ROOT$PREFIX/lib/pkgconfig" "$ROOT$PREFIX/include"
    ln -s "$SDKROOT/usr/include/ffi" "$ROOT$PREFIX/include/ffi"
    printf '%s\n' "prefix=$PREFIX" 'Name: libffi' 'Description: the system libffi' 'Version: 3.4.0' \
        'Cflags: -I${prefix}/include/ffi' 'Libs: -lffi' > "$ROOT$PREFIX/lib/pkgconfig/libffi.pc"
    built
fi
export PATH=$BIN:$ROOT$PREFIX/bin:/usr/bin:/bin:/usr/sbin:/sbin
export PKG_CONFIG_LIBDIR=$ROOT$PREFIX/lib/pkgconfig PKG_CONFIG_SYSROOT_DIR=$ROOT
unset PKG_CONFIG_PATH CFLAGS CPPFLAGS LDFLAGS OBJCFLAGS CPATH LIBRARY_PATH DESTDIR
# No path of this machine in what is built, and no call of something newer than macOS 15 unless the
# code asks for it first.
FLAGS="-ffile-prefix-map=$OUT=. -Werror=unguarded-availability"

# library <name> <meson options...>
library() {
    local name=$1; shift
    : > "$OUT/log/$name.log"
    unpack "$name"
    if [ "$name" = glib ]; then
        mkdir -p "$OUT/src/glib/subprojects/packagecache"
        awk '$1 == "wrap" { print $2 }' "$HERE/sources" | while read -r f; do
            cp "$OUT/dl/$f" "$OUT/src/glib/subprojects/packagecache/$f"
        done
    fi
    logged meson setup "$OUT/src/$name/_build" "$OUT/src/$name" --prefix "$PREFIX" --libdir lib \
        --buildtype release --wrap-mode nodownload -Dc_args="$FLAGS" -Dobjc_args="$FLAGS" "$@"
    logged ninja -j"$JOBS" -C "$OUT/src/$name/_build"
    logged env DESTDIR="$ROOT" meson install -C "$OUT/src/$name/_build" --no-rebuild
}

# glib stays a library of its own (LGPL: whoever has the app can put another in its place); the
# others go into the program.
GLIB="-Dtests=false -Dnls=disabled -Dintrospection=disabled -Ddocumentation=false -Dman-pages=disabled
      -Dlibelf=disabled -Ddtrace=disabled -Dsysprof=disabled
      -Dpcre2:default_library=static -Dproxy-libintl:default_library=static"
if step glib "$(pin glib 3) $GLIB $(awk '$1 == "wrap" { print $3 }' "$HERE/sources")"; then library glib $GLIB; built; fi
PIXMAN="-Ddefault_library=static -Dtests=disabled -Ddemos=disabled -Dgtk=disabled -Dlibpng=disabled -Dopenmp=disabled"
if step pixman "$(pin pixman 3) $PIXMAN"; then library pixman $PIXMAN; built; fi
if step slirp "$(pin slirp 3)"; then library slirp -Ddefault_library=static; built; fi
DTC="-Ddefault_library=static -Dtools=false -Dtests=false -Dpython=disabled -Dyaml=disabled -Dvalgrind=disabled"
if step dtc "$(pin dtc 3) $DTC"; then library dtc $DTC; built; fi

# OpenGL for the guest (MAC-RUNNER 4.3): virglrenderer draws what the guest sends with OpenGL ES, ANGLE is
# OpenGL ES on Metal, and epoxy finds ANGLE's functions when the first is called: a machine without 3D
# never loads it. Its headers go where the two that come after it look.
if step angle "$(commit angle) $(sha "$HERE/angle/CMakeLists.txt") $(sums angle)"; then
    : > "$OUT/log/angle.log"
    unpack angle
    A=$OUT/src/angle/Source/ThirdParty/ANGLE
    logged "$CMAKE" -G Ninja -S "$HERE/angle" -B "$OUT/src/angle/_build" -DANGLE_SOURCE="$A" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_MAKE_PROGRAM="$BIN/ninja" \
        -DCMAKE_OSX_SYSROOT="$SDKROOT" -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET" \
        -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" -DCMAKE_OBJCXX_COMPILER="$CXX" \
        -DCMAKE_C_FLAGS="$FLAGS" -DCMAKE_CXX_FLAGS="$FLAGS" -DCMAKE_OBJCXX_FLAGS="$FLAGS"
    logged ninja -j"$JOBS" -C "$OUT/src/angle/_build"
    logged env DESTDIR="$ROOT" "$CMAKE" --install "$OUT/src/angle/_build"
    cp -R "$A/include/EGL" "$A/include/KHR" "$ROOT$PREFIX/include/"
    built
fi
FLAGS="$FLAGS -I$ROOT$PREFIX/include"
EPOXY="-Ddefault_library=static -Degl=yes -Dglx=no -Dx11=false -Dtests=false"
if step epoxy "$(pin epoxy 3) $EPOXY $(sums epoxy)"; then library epoxy $EPOXY; built; fi
VIRGL="-Ddefault_library=static -Dplatforms=egl -Dvenus=false -Dvideo=false -Dtests=false"
if step virgl "$(commit virgl) $VIRGL $(sums virgl)"; then library virgl $VIRGL; built; fi

# QEMU with every option off but these. No TCG: the app runs its guest on the hypervisor or not at
# all, and a program without a code generator needs no leave to make memory executable. No virtfs:
# the Mac's folders reach the guest through the app (MAC-RUNNER 4.4).
QEMU="--target-list=aarch64-softmmu --without-default-features --without-default-devices
      --with-devices-aarch64=thylacine --disable-download --disable-docs --disable-tools --disable-user
      --disable-tcg --enable-hvf --enable-gio --enable-dbus-display --enable-pixman --enable-coreaudio
      --enable-opengl --enable-virglrenderer
      --enable-slirp --enable-fdt=system --enable-stack-protector --disable-install-blobs"
if step qemu "$(pin qemu 3) $QEMU $(cat "$HERE/thylacine.mak") $(sums qemu)"; then
    : > "$OUT/log/qemu.log"
    unpack qemu
    cp "$HERE/thylacine.mak" "$OUT/src/qemu/configs/devices/aarch64-softmmu/thylacine.mak"
    mkdir -p "$OUT/src/qemu/_build"
    cd "$OUT/src/qemu/_build"
    logged ../configure --prefix="$PREFIX" --python="$BIN/python3" --cc="$CC" --objcc="$CC" --host-cc="$CC" $QEMU \
        --extra-cflags="$FLAGS" --extra-objcflags="$FLAGS" --extra-ldflags="-L$ROOT$PREFIX/lib"
    logged ninja -j"$JOBS" qemu-system-aarch64 qemu-xpc-aarch64
    cd "$REPO"
    built
fi

say "the service"
STEP=service; : > "$OUT/log/service.log"
H=$OUT/helper; X=$H/thylacine-vmm.xpc
rm -rf "${OUT:?}/helper"
mkdir -p "$X/Contents/MacOS" "$X/Contents/Frameworks" "$X/Contents/Resources/licences"
cp "$HERE/Info.plist" "$X/Contents/Info.plist"
# On whose terms each part is given, and what it was built from.
terms() { # <part> <file in $OUT/src>...
    local part=$1 f; shift
    mkdir "$X/Contents/Resources/licences/$part"
    for f; do cp "$OUT/src/$f" "$X/Contents/Resources/licences/$part/"; done
}
terms qemu qemu/COPYING qemu/COPYING.LIB qemu/LICENSE
terms glib glib/COPYING
terms pcre2 glib/subprojects/pcre2-10.46/LICENCE.md
terms proxy-libintl glib/subprojects/proxy-libintl-0.5/COPYING
terms pixman pixman/COPYING
terms slirp slirp/COPYRIGHT
terms dtc dtc/README.license dtc/GPL dtc/BSD-2-Clause
terms angle angle/Source/ThirdParty/ANGLE/LICENSE
terms xxhash angle/Source/ThirdParty/ANGLE/src/common/third_party/xxhash/LICENSE
terms ceval angle/Source/ThirdParty/ANGLE/src/third_party/ceval/LICENSE
# compression_utils_portable.cc names the LICENSE of Chromium's own repository, which ANGLE has not.
terms chromium
cp "$HERE/angle/LICENSE.chromium" "$X/Contents/Resources/licences/chromium/LICENSE"
terms epoxy epoxy/COPYING
terms virglrenderer virgl/COPYING
mkdir "$X/Contents/Resources/source"
cp "$HERE/sources" "$HERE/build.sh" "$HERE/git-tree.py" "$HERE/thylacine.mak" "$HERE/angle/CMakeLists.txt" "$X/Contents/Resources/source/"
cp -R "$HERE"/../*-patches "$X/Contents/Resources/source/"
cp "$OUT/src/qemu/_build/qemu-xpc-aarch64" "$X/Contents/MacOS/thylacine-vmm"
cp "$OUT/src/qemu/_build/qemu-system-aarch64" "$H/qemu-system-aarch64"

# The libraries it names by the prefix's path, and theirs, go beside it, and the one epoxy opens.
ours() { otool -L "$1" | awk -v p="$PREFIX/" 'index($1, p) == 1 { print $1 }'; }
todo="$(ours "$X/Contents/MacOS/thylacine-vmm") $PREFIX/lib/libangle.dylib"
while [ -n "$todo" ]; do
    more=
    for lib in $todo; do
        f=$X/Contents/Frameworks/${lib##*/}
        [ -f "$f" ] && continue
        cp "$ROOT$lib" "$f"; chmod u+w "$f"
        more="$more $(ours "$f")"
    done
    todo=${more# }
done
retarget() { # <file> <the rpath it finds the libraries by, or - for a library>
    local args=() lib r
    for lib in $(ours "$1"); do args+=(-change "$lib" "@rpath/${lib##*/}"); done
    # Meson's own: the directory of every library it found, on this Mac.
    for r in $(otool -l "$1" | awk '$1 == "cmd" { c = $2 } c == "LC_RPATH" && $1 == "path" { print $2 }'); do
        args+=(-delete_rpath "$r")
    done
    case "$1" in *.dylib) args+=(-id "@rpath/${1##*/}") ;; esac
    [ "$2" = - ] || args+=(-add_rpath "$2")
    install_name_tool "${args[@]}" "$1" 2>> "$OUT/log/service.log"
}
for f in "$X/Contents/MacOS/thylacine-vmm" "$H/qemu-system-aarch64" "$X"/Contents/Frameworks/*.dylib; do
    logged dsymutil "$f" -o "$H/${f##*/}.dSYM"
    # QEMU's build hangs an icon on the program as a resource fork, which a bundle's signature refuses.
    xattr -c "$f"
    strip -S "$f" 2>> "$OUT/log/service.log"
    case "$f" in
        *.dylib)         retarget "$f" - ;;
        */thylacine-vmm) retarget "$f" @executable_path/../Frameworks ;;
        *)               retarget "$f" @executable_path/thylacine-vmm.xpc/Contents/Frameworks ;;
    esac
done
for f in "$X"/Contents/Frameworks/*.dylib; do logged codesign --force --sign - "$f"; done
logged codesign --force --sign - --entitlements "$HERE/helper.entitlements" "$H/qemu-system-aarch64"
logged codesign --force --sign - --entitlements "$HERE/helper.entitlements" "$X"
"$BIN/python3" "$HERE/../check-macho.py" --macos "$MACOSX_DEPLOYMENT_TARGET" --forbid "$OUT" --forbid "$HOME" "$X"
say "$X ($(du -sk "$X" | cut -f1) KiB)"
