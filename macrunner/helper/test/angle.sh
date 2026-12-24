#!/usr/bin/env bash
# OpenGL in the helper without a machine (angle.m): after build.sh, with the libraries it built and the
# libangle.dylib it put in the service.
#
#   macrunner/helper/test/angle.sh [<build directory>]   exit 0 pass, 1 fail
set -u
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../../.." && pwd)
out=${1:-${THYLACINE_MACRUNNER_BUILD:-$repo/build/macrunner}}
root=$out/root/var/empty/thylacine-vmm
libs=$out/helper/thylacine-vmm.xpc/Contents/Frameworks
[ -f "$root/lib/libepoxy.a" ] && [ -f "$libs/libangle.dylib" ] || { echo "FAIL: nothing built in $out (macrunner/helper/build.sh)"; exit 1; }
work=$(mktemp -d) || exit 1
trap 'rm -rf "${work:?}"' EXIT
xcrun clang -Wall -Wextra -Wno-unused-parameter -Werror -Wno-four-char-constants -O1 -mmacosx-version-min=15.0 \
    -I"$root/include" "$here/angle.m" "$root/lib/libepoxy.a" -Wl,-rpath,"$libs" \
    -framework Foundation -framework Metal -framework IOSurface -o "$work/angle" || { echo "FAIL: angle.m does not build"; exit 1; }
"$work/angle"; rc=$?
[ $rc -le 1 ] || echo "FAIL: it ended with $rc"
[ $rc -eq 0 ]
