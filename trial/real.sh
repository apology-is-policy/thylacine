#!/bin/bash
# real.sh <the app's binary> <keys> <name>: the real app in front, attached to the window test's machine, and real keys: ONLY on a Mac that is nobody's (Shift-Command-Q).
set -u; bin=$1 keys=$2 name=$3; t=$PWD/macrunner/app/test
b=$RUNNER_TEMP/$name.app; mkdir -p "$b/Contents/MacOS"; cp macrunner/app/Info.plist "$b/Contents/"; cp "$bin" "$b/Contents/MacOS/Thylacine"; codesign --force --sign - "$b"
# the window test's own functions, up to its first leg
sed '/^rc=0$/,$d' "$t/headless.sh" > "$t/real-functions.sh"; THYLACINE_MAC_APP=$bin; export THYLACINE_MAC_APP; . "$t/real-functions.sh"
d=$RUNNER_TEMP/r-$name; mkdir "$d"; cd "$d" || exit 1; start_qemu "$name" || exit 1
open -n "$b" --args --attach "$PWD/q.sock" --exit-after 24; sleep 5
/usr/bin/perl -e 'alarm 60; exec @ARGV' "$keys" few "$PWD/log" || echo "hand rc $?"; cat log
echo "REAL $name: QEMU had: $(seen 640 480)"; pkill -x Thylacine; sleep 1; quit_qemu
