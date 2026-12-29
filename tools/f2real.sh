#!/bin/bash
# f2real.sh <starts>: the keys of headless.sh's real leg in their order, many times: the app anew, Command's keys, Control-F2, Right, Down. Where no menu came up: what the app does then, and two more attempts.
[ "${GITHUB_ACTIONS:-}" = true ] || exit 77
d=$RUNNER_TEMP/f2; b=$d/Thylacine.app; mkdir -p "$b/Contents/MacOS"; cp macrunner/app/Info.plist "$b/Contents/"; cp macrunner/app/target/release/thylacine-mac "$b/Contents/MacOS/Thylacine"; codesign --force --sign - "$b" 2>/dev/null
here=$PWD/macrunner/app/test; swiftc -o "$d/realkeys" "$here/realkeys.swift" || exit 1; cd "$d" || exit 1
qemu-system-aarch64 -machine virt,highmem=off -accel qtest -m 64 -nodefaults -display dbus,p2p=on -device virtio-gpu-pci,id=gpu0 -device virtio-keyboard-pci -device virtio-tablet-pci,id=t,display=gpu0,head=0 -device virtio-mouse-pci \
  -qmp unix:q.sock,server=on,wait=off -qtest unix:t.sock,server=on,wait=off -serial none -monitor none > qemu.out 2>&1 &
sleep 2; python3 -I "$here/as_input_guest.py" t.sock up || exit 1
defaults read com.apple.symbolichotkeys AppleSymbolicHotKeys 2>/dev/null | grep -A8 ' 7 = ' | tr '\n' ' '; echo "(Control-F2's setting, if any)"
o=0 n=0; end=$((SECONDS + 1620))
for i in $(seq "$1"); do
  [ $SECONDS -lt $end ] || break
  open -n "$b" --args --attach "$d/q.sock" --exit-after 90; sleep 5
  ./realkeys a h+command '`+command' q+command+shift 'h+command*4' > with.out 2>&1
  ./realkeys f2+control right down > menu.out 2>&1
  if grep -q '^down: .*Thylacine:101' menu.out; then o=$((o + 1)); else
    n=$((n + 1)); echo "NOT-OPEN at start $i ($(date -u +%T))"; cat with.out menu.out; sample Thylacine 1 -file "s$i" > /dev/null 2>&1; sed -n '/Call graph/,/Total number/p' "s$i" | head -60 | cut -c1-170
    log show --last 14s --style compact --predicate 'process == "Thylacine" OR (process == "WindowServer" AND eventMessage CONTAINS[c] "hot")' 2>/dev/null | tail -40 | cut -c1-260
    for k in 1 2; do ./realkeys escape f2+control right down > again.out 2>&1; grep -q '^down: .*Thylacine:101' again.out && echo "attempt $((k + 1)): OPEN" || { echo "attempt $((k + 1)): NOT-OPEN"; cat again.out; }; ./realkeys escape escape > /dev/null; done
  fi
  pkill -x Thylacine; sleep 1
done
echo "SUM starts $((o + n)) open $o not $n"
