#!/usr/bin/env bash
# OpenGL in the helper without a machine (angle.m, virgl.m): after build.sh, with the libraries it built
# and the libangle.dylib it put in the service.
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
bad=0
# What has been freed is overwritten, so that a use of it does not pass by luck.
export MallocScribble=1
# one <name> <libraries...>
one() {
    local name=$1 rc
    shift
    xcrun clang -Wall -Wextra -Wno-unused-parameter -Werror -Wno-four-char-constants -O1 -mmacosx-version-min=15.0 \
        -I"$root/include" -I"$out/src/virgl/src" "$here/$name.m" "$@" "$root/lib/libepoxy.a" -Wl,-rpath,"$libs" \
        -framework Foundation -framework Metal -framework IOSurface -o "$work/$name" ||
        { echo "FAIL: $name.m does not build"; bad=1; return; }
    "$work/$name"; rc=$?
    [ $rc -le 1 ] || echo "FAIL: $name ended with $rc"
    [ $rc -eq 0 ] || bad=1
}
one angle
one virgl "$root/lib/libvirglrenderer.a"
exit $bad
