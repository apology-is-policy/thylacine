#!/bin/bash
# many1.sh <old|new> <boots> <slow|asis>: the picked tests of wipemut2, once in each of many fresh boots under TCG on four CPUs, as the controls of run.sh do it. old = the thread beside as it was; slow = it takes 20 ms before it says that it ran. What was red, and how often.
set -u; L=/usr/lib/llvm-22; K=build/kernel; mkdir -p build/f
python3 -B .fault/wipemut2.py list K > build/list; python3 -B .fault/pick.py . build/list || exit 1
[ "$1" = new ] || python3 -B .fault/oldbeside.py . || exit 1
[ "$3" = asis ] || python3 - <<'P' || exit 1
p="kernel/test/test.c"; s=open(p).read(); a="    __atomic_store_n(&g_beside_ran, true, __ATOMIC_RELEASE);\n"; assert s.count(a)==1
s=s.replace(a,'    { u64 x, y; __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(x)); do __asm__ __volatile__("isb; mrs %0, cntvct_el0" : "=r"(y)); while (y - x < 1250000u); }\n'+a); open(p,"w").write(s)
P
git diff --stat | tail -n 3
cmake -S . -B $K -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/Toolchain-aarch64-thylacine.cmake -DLLVM_PREFIX=$L -DLLD_PREFIX=$L -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTHYLACINE_SANITIZE= -DKERNEL_TESTS=ON -DTHYLACINE_NO_TICKLESS=OFF > build/cfg 2>&1
{ cmake --build $K -j"$(nproc)" && LLVM_PREFIX=$L tools/regen-halls-symtab.sh $K; } > build/make 2>&1 || { grep -E 'error|undefined' build/make | head -n 8; tail -n 3 build/make; exit 1; }
t00=$(date +%s); for b in $(seq "$2"); do (THYLACINE_ACCEL=tcg THYLACINE_NO_SHARE=1 QEMU=qemu-system-aarch64 tools/run-vm.sh --cpus 4 < /dev/null > build/f/$b.log 2>&1 &); t0=$(date +%s)
  while [ $(( $(date +%s) - t0 )) -lt 120 ]; do sleep 0.3; grep -aqE 'EXTINCTION: ' build/f/$b.log && break; done; pkill qemu-system; sleep 0.7
  r=$(grep -aoE 'FAIL: [^\r]*' build/f/$b.log | sort | uniq -c | tr '\n' ';'); [ -z "$r" ] || echo "boot $b: $r"; done
echo "ALL $*: $(grep -alE '\[test\] long_loops.an_image_is_wiped' build/f/*.log | wc -l) boots ran it, $(grep -alE 'EXTINCTION: pace: the suite is over' build/f/*.log | wc -l) came to the end, $(cat build/f/*.log | grep -aoE 'tests: [0-9]+/[0-9]+ [A-Z]+' | sort | uniq -c | tr '\n' ';') in $(( $(date +%s) - t00 )) s; reds:"
cat build/f/*.log | grep -aoE 'FAIL: [^\r]*' | sort | uniq -c; echo END
