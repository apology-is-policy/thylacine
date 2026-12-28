#!/bin/bash
# psloop.sh SECONDS: boots the tracing kernel again and again, one guest at a time, each until its extinction; out.txt has every [measure] and [trace] line behind the boot's number.
end=$(( $(date +%s) + $1 )); n=0; : > out.txt
while [ "$(date +%s)" -lt "$end" ]; do
  n=$((n + 1)); rm -f build/boot.log
  (THYLACINE_MEM_MIB=2048 THYLACINE_GIC=3 THYLACINE_ACCEL=tcg THYLACINE_NO_SHARE=1 THYLACINE_QEMU=$RUNNER_TEMP/qemu-system-aarch64 tools/run-vm.sh --cpus 4 < /dev/null > build/boot.log 2>&1 &)
  for i in $(seq 240); do sleep 0.5; grep -aq 'EXTINCTION:' build/boot.log 2>/dev/null && break; done
  sleep 0.3; tr -d '\r' < build/boot.log | grep -aE '^\[(measure|trace)\]|^EXTINCTION' | sed "s/^/$n /" >> out.txt
  sudo pkill qemu-system; while pgrep qemu-system > /dev/null; do sleep 0.2; done
done
echo "SUMMARY boots $n"
