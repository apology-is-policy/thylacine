#!/usr/bin/env bash
# The hidden helper's interface (docs/MAC-RUNNER.md 4.1), from outside the app. macOS finds a service by
# the bundle of the program that asks for it, so each part runs in a copy of the bundle:
#   answers   a program in the app's place (service.c) sends what the app never does, and the service
#             refuses each in words and goes on; a machine is started once, `wait` is answered to nobody
#             but its owner, who gets no answer, and the process ends when the owner lets go;
#   mute      a program in the service's place takes every message and answers none: the app says so after
#             its limit, ends with 1 and leaves nothing.
#
#   macrunner/app/test/service.sh <build directory> [<part>...]    exit 0 pass, 1 fail
#   THYLACINE_MAC_BUNDLE=<Thylacine.app>   (default: build/macrunner/Thylacine.app)
set -u
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../../.." && pwd)
bundle=${THYLACINE_MAC_BUNDLE:-$repo/build/macrunner/Thylacine.app}
build=${1:?usage: service.sh <build directory> [<part>...]}; shift
parts=${*:-answers mute}
[ -d "$bundle" ] || { echo "FAIL: no bundle at $bundle (macrunner/bundle.sh)"; exit 1; }
work=$(mktemp -d "$(getconf DARWIN_USER_TEMP_DIR)/ts.XXXXXX") || exit 1
failed=
trap 'if [ -n "$failed" ]; then echo "kept: $work"; else rm -rf "${work:?}"; fi' EXIT
bad() { echo "FAIL: $*"; failed=1; }

# Foundation has the run loop the service's Info.plist asks for.
with() { # <copy> <path in the bundle> <C source>: a copy of the bundle with that program in the path's place
    cp -cR "$bundle" "$work/$1" && clang -fblocks -Wall -Wextra -Werror -framework Foundation -o "$work/$1/$2" "$3" &&
        codesign --force --sign - "$work/$1/${2%/Contents/MacOS/*}" 2> "$work/sign" &&
        codesign --force --sign - "$work/$1" 2>> "$work/sign" || { bad "no copy of the bundle: $(cat "$work/sign")"; return 1; }
}

part_answers() {
    with asks.app Contents/MacOS/Thylacine "$here/service.c" || return
    cat > "$work/want" <<'WANT'
wait before a machine: there is no machine of yours here to wait for
no arguments: no argv: an array of strings
an argument that is a number: an argument is not a string
a hole: an argument names a file descriptor that was not sent
a descriptor that is text: one of fds is not a file descriptor
a machine: taken
a second one: a machine has been started here already
a second one, on another connection: a machine has been started here already
wait on another connection: there is no machine of yours here to wait for
wait: no answer
the connection is let go of: the process ends
WANT
    "$work/asks.app/Contents/MacOS/Thylacine" > "$work/said" 2> "$work/log"
    diff "$work/want" "$work/said" || { bad "answers: not what the service should say: $(head -3 "$work/log")"; return; }
    echo "PASS: answers"
}

part_mute() {
    cat > "$work/mute.c" <<'C'
#include <xpc/xpc.h>
static void take(xpc_connection_t peer)
{
    // Kept: a message that is let go of without an answer is an error at its sender's, at once.
    xpc_connection_set_event_handler(peer, ^(xpc_object_t event) { xpc_retain(event); });
    xpc_connection_activate(peer);
}
int main(void) { xpc_main(take); }
C
    with mute.app Contents/XPCServices/thylacine-vmm.xpc/Contents/MacOS/thylacine-vmm "$work/mute.c" || return
    mkdir "$work/tmp"
    local t0=$SECONDS rc
    TMPDIR=$work/tmp "$work/mute.app/Contents/MacOS/Thylacine" --boot "$build" --silent --no-activate \
        --logs "$work/logs" --snarf-memory probe --exit-after 60 2> "$work/err" &
    local pid=$!
    while kill -0 $pid 2>/dev/null; do
        [ $((SECONDS - t0)) -lt 40 ] || { bad "mute: the app is still there after 40 s"; kill -9 $pid; }
        sleep 0.2
    done
    wait $pid; rc=$?
    [ $rc -eq 1 ] || bad "mute: the app ended with $rc, not 1"
    grep -q 'no answer from org.thylacine.mac.vmm in 20 s' "$work/err" || bad "mute: the app said $(tail -2 "$work/err")"
    [ -z "$(ls -A "$work/tmp")" ] || bad "mute: left in the temporary directory: $(ls -A "$work/tmp")"
    [ -n "$failed" ] || echo "PASS: mute ($((SECONDS - t0)) s)"
}

for part in $parts; do
    declare -F "part_$part" > /dev/null || { bad "no such part: $part"; continue; }
    "part_$part"
done
[ -z "$failed" ]
