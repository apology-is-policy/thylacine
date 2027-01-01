#!/bin/bash
# helperexit.sh BUILDDIR OUTDIR. Reuse the Linux engine test linker.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$2"
out=$(cd "$2" && pwd)
bash "$here/storetest.sh" "$1" "$here/helperexit.cpp" "$out" link

# No identifiers means startup fails before the engine runs. Prove the
# handler is registered and visible on ordinary exit.
status=0
timeout 30 "$out/storetest" > "$out/startup.out" || status=$?
if [ "$status" != 1 ] || ! printf 'exit handler\n' | cmp - "$out/startup.out"; then
    echo "HELPER RED startup, status $status"
    exit 1
fi

# A valid process number and an unused, owned descriptor get us to the
# real run loop. Its last action must be explicit platform finalization.
status=0
timeout 30 "$out/storetest" 1 3 3</dev/null > "$out/normal.out" || status=$?
if [ "$status" != 0 ] || ! printf 'finalized\n' | cmp - "$out/normal.out"; then
    echo "HELPER RED normal exit, status $status"
    exit 1
fi
echo "HELPER ok startup and normal exit"
