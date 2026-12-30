#!/bin/bash
# many.sh <old|new> <rounds in a boot> <boots>: the tests that have a thread beside, again and again in one kernel under TCG on four CPUs; what was red, and how often
set -u; L=/usr/lib/llvm-22; K=build/kernel; mkdir -p build/f; [ "$1" = new ] || python3 -B .fault/oldbeside.py . || exit 1
echo "x K long_loops.an_image_is_wiped long_loops.a_cache_is_wiped long_loops.a_large_block phys.who_waits_for_a_turn_keeps_no_cache_off" > build/list; python3 -B .fault/pick.py . build/list || exit 1
python3 - "$2" <<'P' || exit 1
import sys; p="kernel/test/test.c"; s=open(p).read(); a="    for (int i = 0; g_tests[i].fn != NULL; i++) {\n        bool wanted"; assert s.count(a)==1; open(p,"w").write(s.replace(a,"    for (int rr = 0; rr < "+sys.argv[1]+"; rr++)\n"+a))
P
cmake -S . -B $K -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/Toolchain-aarch64-thylacine.cmake -DLLVM_PREFIX=$L -DLLD_PREFIX=$L -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTHYLACINE_SANITIZE= -DKERNEL_TESTS=ON -DTHYLACINE_NO_TICKLESS=OFF > build/cfg 2>&1
{ cmake --build $K -j"$(nproc)" && LLVM_PREFIX=$L tools/regen-halls-symtab.sh $K; } > build/make 2>&1 || { grep -E 'error|undefined' build/make | head -n 8; tail -n 3 build/make; exit 1; }
for b in $(seq "$3"); do (THYLACINE_ACCEL=tcg THYLACINE_NO_SHARE=1 QEMU=qemu-system-aarch64 tools/run-vm.sh --cpus 4 < /dev/null > build/f/$b.log 2>&1 &); t0=$(date +%s)
  while [ $(( $(date +%s) - t0 )) -lt 240 ]; do sleep 1; grep -aqE 'EXTINCTION: ' build/f/$b.log && break; done; pkill qemu-system; sleep 1
  echo "$1 boot $b: $(grep -acE '\[test\] ' build/f/$b.log) runs, $(( $(date +%s) - t0 )) s; $(grep -aoE 'tests: [^\r]*|EXTINCTION: [^\r]*' build/f/$b.log | head -n 1)"; grep -aoE 'FAIL: [^\r]*' build/f/$b.log | sort | uniq -c; done
echo "ALL $1: $(cat build/f/*.log | grep -acE '\[test\] long_loops.an_image_is_wiped') of the image, reds:"; cat build/f/*.log | grep -aoE 'FAIL: [^\r]*' | sort | uniq -c; echo END
