#!/bin/bash
# run.sh <table> <i> <n>: part i (from 0) of n of the planted kernel faults of .fault/<table>.py, each a kernel of its own and a short boot under TCG. The unchanged kernel is in every part.
set -u; T=.fault/$1.py; L=/usr/lib/llvm-22; K=build/kernel; mkdir -p build/f; bad=0
python3 -B "$T" check . || exit 1; python3 -B "$T" list K > build/list; python3 -B .fault/pick.py . build/list || exit 1
git -c user.name=aux -c user.email=aux@local commit -qam pick || exit 1
cmake -S . -B $K -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/Toolchain-aarch64-thylacine.cmake -DLLVM_PREFIX=$L -DLLD_PREFIX=$L -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTHYLACINE_SANITIZE=${SAN:-} -DKERNEL_TESTS=ON -DTHYLACINE_NO_TICKLESS=OFF > build/cfg 2>&1 || { tail -n 20 build/cfg; exit 1; }
while read -r m _ want; do git checkout -q -- . && python3 -B "$T" . "$m" || { echo "BAD $m: not planted"; bad=1; continue; }
  { rm -f $K/thylacine.elf $K/thylacine.bin; cmake --build $K -j"$(nproc)"; } > "build/f/$m.make" 2>&1 < /dev/null && LLVM_PREFIX=$L tools/regen-halls-symtab.sh $K >> "build/f/$m.make" 2>&1 < /dev/null && [ -s $K/thylacine.bin ] || { echo "BAD $m: does not build"; grep -E 'error' "build/f/$m.make" | head -n 5; bad=1; continue; }
  (THYLACINE_ACCEL=tcg THYLACINE_NO_SHARE=1 QEMU=qemu-system-aarch64 tools/run-vm.sh --cpus 4 < /dev/null > "build/f/$m.log" 2>&1 &); t0=$(date +%s)
  while [ $(( $(date +%s) - t0 )) -lt 300 ]; do sleep 1; grep -aqE 'EXTINCTION: ' "build/f/$m.log" && { sleep 1; break; }; [ $(( $(date +%s) - t0 )) -lt 5 ] || pgrep qemu-system > /dev/null || { echo "qemu is gone"; break; }; done
  pkill qemu-system; sleep 1; python3 -B .fault/judge.py "$m" "build/f/$m.log" "$want" || { bad=1; [ "$m" != none ] || tail -n 25 "build/f/$m.log" | cat -v; }
done < <(awk -v i="$2" -v n="$3" '$1 == "none" || NR % n == i' build/list); echo "END $1 $2/$3 bad=$bad"; exit $bad
