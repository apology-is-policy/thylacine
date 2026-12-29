#!/bin/bash
# f2first.sh <starts> <which first: ours|control>: every start is of a bundle that this Mac has not seen (a new directory, identifier and signature): our app and a control app by turns, Control-F2, Right, Down.
[ "${GITHUB_ACTIONS:-}" = true ] || exit 77
d=$RUNNER_TEMP/f2; mkdir -p "$d/ours.app/Contents/MacOS" "$d/control.app/Contents/MacOS"; cp macrunner/app/Info.plist "$d/ours.app/Contents/"; cp macrunner/app/target/release/thylacine-mac "$d/ours.app/Contents/MacOS/Thylacine"
swiftc -o "$d/control.app/Contents/MacOS/Control" tools/f2control.swift && swiftc -o "$d/probe" tools/f2probe.swift || exit 1
cat > "$d/control.app/Contents/Info.plist" <<'P'
<?xml version="1.0" encoding="UTF-8"?><!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>x</string><key>CFBundleName</key><string>Control</string><key>CFBundleExecutable</key><string>Control</string><key>CFBundlePackageType</key><string>APPL</string><key>CFBundleShortVersionString</key><string>1</string><key>CFBundleVersion</key><string>1</string><key>NSHighResolutionCapable</key><true/></dict></plist>
P
here=$PWD/macrunner/app/test; swiftc -o "$d/realkeys" "$here/realkeys.swift" || exit 1; cd "$d" || exit 1
qemu-system-aarch64 -machine virt,highmem=off -accel qtest -m 64 -nodefaults -display dbus,p2p=on -device virtio-gpu-pci,id=gpu0 -device virtio-keyboard-pci -device virtio-tablet-pci,id=t,display=gpu0,head=0 -device virtio-mouse-pci \
  -qmp unix:q.sock,server=on,wait=off -qtest unix:t.sock,server=on,wait=off -serial none -monitor none > qemu.out 2>&1 &
sleep 2; python3 -I "$here/as_input_guest.py" t.sock up || exit 1; ./probe | head -1
try() { ./realkeys "$@" f2+control right down > out 2>&1; grep -q "^down: .*$name:101" out; }
one() { w=$1 i=$2; case $w in ours) name=Thylacine; a=(--args --attach "$d/q.sock" --exit-after 120);; control) name=Control; a=();; esac
  b=$d/$w.$i.app; cp -R "$d/$w.app" "$b"; /usr/libexec/PlistBuddy -c "Set :CFBundleIdentifier org.example.f2.$w$i$RANDOM" "$b/Contents/Info.plist"; codesign --force --sign - "$b" 2>/dev/null
  open -n "$b" "${a[@]}"; sleep 5
  if try; then echo "$w $i OPEN"; else echo "$w $i NOT-OPEN $(date -u +%T)"; cat out; ./probe; try escape && echo "$w $i attempt 2 open" || echo "$w $i attempt 2 not"; ./probe | head -2
    open -a Finder; sleep 2; open "$b"; sleep 2; ./probe | head -2; try escape && echo "$w $i after Finder open" || { echo "$w $i after Finder not"; cat out; }; fi
  pkill -x "$name"; sleep 1; rm -rf "${b:?}"; }
end=$((SECONDS + 1620)); if [ "$2" = ours ]; then o=(ours control); else o=(control ours); fi
for i in $(seq "$1"); do [ $SECONDS -lt $end ] || break; for w in "${o[@]}"; do one "$w" "$i"; done; done | tee said
for w in ours control; do echo "SUM $w open $(grep -c "^$w [0-9]* OPEN" said) not $(grep -c "^$w [0-9]* NOT-OPEN" said)"; done
