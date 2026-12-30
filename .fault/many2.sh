#!/bin/bash
# many2.sh <mode of oldbeside2.py> <boots>: the picked tests of wipemut2, once in each of many fresh boots under TCG on four CPUs, as the controls of run.sh do it. What was red, in which test, and what the look at the thread beside found.
set -u; L=/usr/lib/llvm-22; K=build/kernel; mkdir -p build/f
python3 -B .fault/wipemut2.py list K > build/list; python3 -B .fault/pick.py . build/list && python3 -B .fault/oldbeside2.py . "$1" || exit 1
cmake -S . -B $K -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/Toolchain-aarch64-thylacine.cmake -DLLVM_PREFIX=$L -DLLD_PREFIX=$L -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTHYLACINE_SANITIZE= -DKERNEL_TESTS=ON -DTHYLACINE_NO_TICKLESS=OFF > build/cfg 2>&1
{ cmake --build $K -j"$(nproc)" && LLVM_PREFIX=$L tools/regen-halls-symtab.sh $K; } > build/make 2>&1 || { grep -E 'error|undefined' build/make | head -n 8; tail -n 3 build/make; exit 1; }
reds() { awk '{ gsub(/\r/, ""); if (match($0, /\[test\] [a-z_0-9.]+/)) n = substr($0, RSTART + 7, RLENGTH - 7); i = index($0, "FAIL: "); if (i) print n ": " substr($0, i + 6, 120) }' "$@"; }
t00=$(date +%s); for b in $(seq "$2"); do (THYLACINE_ACCEL=tcg THYLACINE_NO_SHARE=1 QEMU=qemu-system-aarch64 tools/run-vm.sh --cpus 4 < /dev/null > build/f/$b.log 2>&1 &); t0=$(date +%s)
  while [ $(( $(date +%s) - t0 )) -lt 120 ]; do sleep 0.3; grep -aqE 'EXTINCTION: ' build/f/$b.log && break; done; pkill qemu-system; sleep 0.7; done
echo "ALL $*: $(grep -alE '\[test\] long_loops.an_image_is_wiped' build/f/*.log | wc -l) boots ran it, $(grep -alE 'EXTINCTION: pace: the suite is over' build/f/*.log | wc -l) came to the end, $(cat build/f/*.log | grep -aoE 'tests: [0-9]+/[0-9]+ [A-Z]+' | sort | uniq -c | tr '\n' ';') in $(( $(date +%s) - t00 )) s; reds:"
reds build/f/*.log | sort | uniq -c | head -n 40 | sed 's/^/RED /'; echo END
