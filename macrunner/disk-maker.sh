#!/usr/bin/env bash
# Build Stratum's stratum-mkfs for the Mac app, which makes a person's disk with it at the first start
# (docs/SYSTEM-DISK-DESIGN.md 7). libsodium goes into the program, from this repository's copy: one from
# Homebrew is built for the macOS it was installed on. Both are for macOS 15, as the helper is.
#
# usage: disk-maker.sh <build directory>
#   STRATUM_SRC                 Stratum's sources, as for tools/build.sh
#   THYLACINE_MACRUNNER_JOBS    compile jobs (default 6)
# Needs cmake, make and pkg-config, and Apple's command line tools. Leaves in the build directory:
#   disk/stratum-mkfs           signed ad hoc, and tried once
#   disk/from                   `stratum <commit>`: the sources it was made from
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/.." && pwd)
JOBS=${THYLACINE_MACRUNNER_JOBS:-6}
export MACOSX_DEPLOYMENT_TARGET=15.0
die() { echo "disk-maker.sh: $*" >&2; exit 1; }
[ $# = 1 ] || die "usage: disk-maker.sh <build directory>"
[ "$(uname -sm)" = "Darwin arm64" ] || die "this builds on an Apple silicon Mac only"
# shellcheck source=../tools/stratum-src.sh
. "$REPO/tools/stratum-src.sh"
STRATUM=$(stratum_src_dir)
stratum_src_ok "$STRATUM" disk-maker.sh || exit 1
STRATUM=$(cd "$STRATUM" && pwd -P)
SODIUM=$REPO/third_party/libsodium
[ -x "$SODIUM/configure" ] || die "no libsodium at $SODIUM"
mkdir -p "$1/disk"; OUT=$(cd "$1/disk" && pwd -P)
case "$OUT" in *[[:space:]]*) die "the build directory's path has a space in it: $OUT" ;; esac
from=$("$REPO/tools/source-commit.sh" "$STRATUM")

CC=$(xcrun -f clang); SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
export CC SDKROOT
unset CFLAGS CPPFLAGS LDFLAGS CPATH LIBRARY_PATH PKG_CONFIG_PATH DESTDIR
# No path of this machine in it, and no call of something newer than macOS 15.
FLAGS="-ffile-prefix-map=$OUT=. -ffile-prefix-map=$(cd "$SODIUM" && pwd -P)=libsodium -ffile-prefix-map=$STRATUM=stratum -Werror=unguarded-availability"
logged() { "$@" >> "$OUT/log" 2>&1 || { tail -25 "$OUT/log" >&2; die "it failed; the whole log is $OUT/log"; }; }
: > "$OUT/log"; rm -f "$OUT/stratum-mkfs" "$OUT/from"

# Built once for each toolchain and each state of the sources.
key=$({ "$CC" --version; echo "$SDKROOT $FLAGS"; cat "$HERE/disk-maker.sh"; cd "$SODIUM" && find . -type f -exec shasum -a 256 {} + | LC_ALL=C sort; } | shasum -a 256 | cut -d' ' -f1)
if [ "$(cat "$OUT/sodium.key" 2> /dev/null)" != "$key" ]; then
    echo "==> libsodium, for the disk maker"
    rm -rf "${OUT:?}/sodium.key" "${OUT:?}/sodium" "${OUT:?}/root" "${OUT:?}/stratum"
    mkdir "$OUT/sodium"
    cd "$OUT/sodium"
    logged "$SODIUM/configure" --prefix="$OUT/root" --disable-shared --enable-static --disable-dependency-tracking CC="$CC" CFLAGS="-O2 $FLAGS"
    # A checkout gives the files any order in time, and make would have autoconf write some of them anew.
    logged make -j"$JOBS" ACLOCAL=: AUTOCONF=: AUTOMAKE=: AUTOHEADER=: MAKEINFO=: install
    cd "$REPO"
    echo "$key" > "$OUT/sodium.key"
fi

echo "==> stratum-mkfs, for the disk maker"
stratum_build_dir_fits "$OUT/stratum" "$STRATUM"
export PKG_CONFIG_LIBDIR=$OUT/root/lib/pkgconfig
# As tools/build.sh builds the one that a bake uses: the guest's file server opens what this makes.
logged cmake -S "$STRATUM" -B "$OUT/stratum" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER="$CC" -DCMAKE_C_FLAGS="$FLAGS" \
    -DCMAKE_OSX_SYSROOT="$SDKROOT" -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET" \
    -DSTM_ENABLE_PQ=OFF -DSTM_ENABLE_IOURING=OFF -DSTM_ENABLE_LIBAIO=OFF -DSTM_BUILD_TESTS=OFF \
    -DSTM_BUILD_FUZZERS=OFF -DSTM_WERROR=OFF -DSTRATUM_BUILD_TESTING_HOOKS=OFF
logged cmake --build "$OUT/stratum" --target stratum-mkfs -j"$JOBS"
cp "$OUT/stratum/src/cmd/stratum-mkfs/stratum-mkfs" "$OUT/new"
strip -S "$OUT/new"
logged codesign --force --sign - "$OUT/new"

# It makes a disk of 64 GB, as it is asked to by the app, that takes next to nothing of the Mac's.
rm -rf "${OUT:?}/try"; mkdir "$OUT/try"
logged "$OUT/new" "$OUT/try/pool.img" --size 64G --cipher xchacha20-siv --root-uid 4294967294 --root-gid 4294967294 --keyfile "$OUT/try/pool.key"
[ "$(stat -f %z "$OUT/try/pool.img")" = $((64 << 30)) ] || die "the disk it made is not one of 64 GB"
[ "$(stat -f %b "$OUT/try/pool.img")" -lt $((16 << 11)) ] || die "the disk it made takes more than 16 MB"
# What a pool keeps about its files has a place of a fixed size, for good (docs/SYSTEM-DISK-DESIGN.md 7.2).
grep -q '(68719476736 bytes, 2147483648 of them the bootstrap pool)' "$OUT/log" || die "the disk it made has not 2 GiB for its metadata"
[ -s "$OUT/try/pool.key" ] || die "it made no key"
rm -rf "${OUT:?}/try"
[ "$("$REPO/tools/source-commit.sh" "$STRATUM" "$from")" = "$from" ] || die "Stratum's sources changed while this was built"
echo "stratum $from" > "$OUT/from"
mv "$OUT/new" "$OUT/stratum-mkfs"
echo "==> $OUT/stratum-mkfs ($(($(stat -f %z "$OUT/stratum-mkfs") / 1024)) KiB)"
