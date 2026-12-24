#!/usr/bin/env bash
# An access QEMU cannot carry out from the syndrome ends in the guest, not the machine
# (qemu-patches, target/arm/hvf). A guest of a few instructions (abort.S) makes one of each kind at a
# device's registers, jumps there, walks a page table that is not in RAM, asks for each register a
# hypervisor may be asked for, and says what it got. Without the patch QEMU asserts at the first.
#
#   macrunner/helper/test/abort.sh [<qemu-system-aarch64>]   exit 0 pass, 1 fail
#   LLVM_PREFIX   where clang and llvm-objcopy are (default /opt/homebrew/opt/llvm)
set -u
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../../.." && pwd)
qemu=${1:-${THYLACINE_MACRUNNER_BUILD:-$repo/build/macrunner}/helper/qemu-system-aarch64}
llvm=${LLVM_PREFIX:-/opt/homebrew/opt/llvm}/bin
work=$(mktemp -d) || exit 1
pid=
trap '[ -z "$pid" ] || kill -9 "$pid" 2>/dev/null; rm -rf "${work:?}"' EXIT
"$llvm/clang" -target aarch64-none-elf -march=armv8.2-a -c "$here/abort.S" -o "$work/abort.o" &&
    "$llvm/llvm-objcopy" -O binary -j .text "$work/abort.o" "$work/abort.bin" || { echo "FAIL: abort.S does not build"; exit 1; }

# esr: 0x25 is an abort of the same EL and 0x24 one of a lower EL (in bits 26 and up), 0x40 says a
# write, 0x100 a cache operation or an address translation, 0x10 an external abort; 0x21 and 0x20 are
# the same two for an instruction that cannot be fetched, 0x15 a program's word that it got no abort.
# far is the address, and at is 0 for the instruction itself.
# An exclusive access to a device's memory may be refused by the CPU itself, as one it has no such access for
# (0x35), before a hypervisor is asked: that ends in the guest as well, and is taken for the other. How
# many of the registers are undefined is the CPU's affair.
cat > "$work/want" <<'WANT'
plain 0000000000000011
simd-load esr=0000000096000010 far=0000000009000fe0 at=0000000000000000
simd-store esr=0000000096000050 far=0000000009000fe0 at=0000000000000000
pair esr=0000000096000010 far=0000000009000fe0 at=0000000000000000
exclusive esr=0000000096000010 far=0000000009000fe0 at=0000000000000000
program esr=0000000092000010 far=0000000009000fe0 at=0000000000000000
program-pair esr=0000000092000010 far=0000000009000fe0 at=0000000000000000
program-exclusive esr=0000000092000010 far=0000000009000fe0 at=0000000000000000
jump esr=0000000086000010 far=0000000009000fe0 at=0000000000000000
registers undefined: some
program-counter svc
walk esr=0000000096000010 far=0000000100000000 at=0000000000000000
walk-cache esr=0000000096000150 far=0000000100000000 at=0000000000000000
walk-translate esr=0000000096000150 far=0000000100000000 at=0000000000000000
walk-jump esr=0000000086000010 far=0000000100000000 at=0000000000000000
cache no exception
end
WANT
"$qemu" -nodefaults -no-user-config -machine virt,gic-version=3,accel=hvf -cpu host -m 64 -display none \
    -serial "file:$work/said" -kernel "$work/abort.bin" 2> "$work/qemu" < /dev/null &
pid=$!
for _ in $(seq 100); do kill -0 $pid 2>/dev/null || break; sleep 0.1; done
if kill -9 $pid 2>/dev/null; then echo "FAIL: the machine did not end in 10 s"; fi
wait $pid; rc=$?; pid=
head -5 "$work/qemu" | sed 's/^/qemu: /'
sed -e '/^exclusive /s/ esr=0000000096000035 / esr=0000000096000010 /' \
    -e '/^program-exclusive /s/ esr=0000000092000035 / esr=0000000092000010 /' \
    -e 's/^registers undefined: [0-9a-f]*$/registers undefined: some/' \
    -e 's/^program-counter esr=0000000056000000 .*/program-counter svc/' "$work/said" > "$work/heard"
[ "$(wc -l < "$work/qemu")" -le 4 ] || { echo "FAIL: a guest can fill QEMU's log"; rc=1; }
if [ $rc -eq 0 ] && diff "$work/want" "$work/heard"; then
    echo "PASS: $(grep -c esr= "$work/said") accesses ended in the guest, $(wc -l < "$work/qemu" | tr -d ' ') lines from QEMU"
    exit 0
fi
echo "FAIL: QEMU ended with $rc; the guest said:"; cat "$work/said"
exit 1
