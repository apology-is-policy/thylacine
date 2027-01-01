#!/bin/bash
# corekeep.sh DIR PID SIGNAL: the kernel's core handler: who fell, its threads' names, and the core itself (the first twelve)
PATH=/usr/bin:/bin; d=$1 p=$2
{ echo "signal $3"; echo "line $(tr '\0' ' ' < /proc/$p/cmdline)"; echo "run $(tr '\0' '\n' < /proc/$p/environ | sed -n 's|^HOME=.*/home-||p' | head -n 1)"; for t in /proc/$p/task/*; do echo "thread ${t##*/} $(cat "$t/comm")"; done; } > "$d/who.$p" 2>&1
if [ "$(ls "$d" | grep -c '^core')" -lt 12 ]; then cat > "$d/core.$p"; else cat > /dev/null; fi
chmod a+r "$d"/*
