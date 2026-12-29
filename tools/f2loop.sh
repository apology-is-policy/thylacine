#!/bin/bash
# f2loop.sh <starts>: our app in front of a QEMU without a guest, and TextEdit, by turns: each started anew, three attempts at the menu bar each time
[ "${GITHUB_ACTIONS:-}" = true ] || exit 77
d=$RUNNER_TEMP/f2; b=$d/Thylacine.app; mkdir -p "$b/Contents/MacOS"; cp macrunner/app/Info.plist "$b/Contents/"; cp macrunner/app/target/release/thylacine-mac "$b/Contents/MacOS/Thylacine"; codesign --force --sign - "$b" 2>/dev/null
swiftc -o "$d/menukeys" tools/menukeys.swift || exit 1; here=$PWD/macrunner/app/test; cd "$d" || exit 1
qemu-system-aarch64 -machine virt,highmem=off -accel qtest -m 64 -nodefaults -display dbus,p2p=on -device virtio-gpu-pci,id=gpu0 -device virtio-keyboard-pci -device virtio-tablet-pci,id=t,display=gpu0,head=0 -device virtio-mouse-pci \
  -qmp unix:q.sock,server=on,wait=off -qtest unix:t.sock,server=on,wait=off -serial none -monitor none > qemu.out 2>&1 &
sleep 2; python3 -I "$here/as_input_guest.py" t.sock up || exit 1
for i in $(seq "$1"); do
  open -n "$b" --args --attach "$d/q.sock" --exit-after 60; sleep 4; ./menukeys 3 | sed "s/^/ours $i /"; pkill -x Thylacine; sleep 1
  echo "text $i" > "t$i.txt"; open -n -a TextEdit "t$i.txt"; sleep 4; ./menukeys 3 | sed "s/^/textedit $i /"; pkill -x TextEdit; sleep 1
done > said; cat said
for w in ours textedit; do echo "SUM $w open $(grep "^$w " said | grep -c ' OPEN') not $(grep "^$w " said | grep -c 'NOT-OPEN')"; done
