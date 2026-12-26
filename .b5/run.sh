#!/bin/bash
# run.sh PROGRAM DIR: on a throwaway Linux machine, pagepaint over every test page. DIR holds the pages, the pictures, one .out per step and `steps` (a line
# "STEP name rc N Ss" each). A step that is red says why in why-*.out: the stacks of what crashed, or of every process 20 seconds into a second try.
set -uo pipefail
b=$1; cd "$2" || exit 1
command -v gdb > /dev/null && command -v strace > /dev/null || { sudo apt-get update -q; sudo apt-get install -y -q gdb strace; } > gdb-install.log 2>&1
ulimit -c unlimited; sudo sysctl -q "kernel.core_pattern=|/usr/bin/dd of=$PWD/core.%p status=none" # not a path: a page's process has another root
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0 || true # Ubuntu's; without it a page's process keeps the host's root
stacks() { for c in core.*; do [ -f "$c" ] || continue; echo "== $c: $(file "$c" | grep -oE "execfn[^,]*|from '[^']*'" | tr '\n' ' ')"; timeout 120 gdb -batch -nx -iex 'set debuginfod enabled off' -ex 'info program' -ex 'bt 40' -ex 'info registers pc sp x0 x1 x8' -ex 'thread apply all bt 12' "$b" "$c" 2>&1 | grep -vE '^(\[New|warning|\[Thread)' | cut -c1-260 | head -n 260; sudo rm -f "$c"; done; }
step() { # name, lines to show, command
    local n=$1 lines=$2 r=0 s; shift 2; s=$(date +%s); "$@" > "$n.out" 2>&1 || r=$?
    echo "STEP $n rc $r $(( $(date +%s) - s ))s" | tee -a steps; tail -n "$lines" "$n.out" | cut -c1-300
    ls core.* > /dev/null 2>&1 && { stacks > "why-$n.out"; echo "a crash, see why-$n.out:"; grep -E '^(==|#)' "why-$n.out" | head -n 30 | cut -c1-200; }
    return $r
}
hung() { # name, command: where every process stands
    local n=$1 e p; shift; "$@" > "again-$n.out" 2>&1 & sleep 20
    for p in $(ls /proc | grep -E '^[0-9]+$'); do e=$(readlink "/proc/$p/exe" 2> /dev/null) || continue; [ "$e" = "$b" ] || continue
        echo "== $p $(tr '\0' ' ' < "/proc/$p/cmdline")"; sudo timeout 60 gdb -batch -nx -iex 'set debuginfod enabled off' -p "$p" -ex 'thread apply all bt 25' 2>&1 | grep -E '^(Thread|#)' | cut -c1-260 | head -n 400; done > "why-$n-hung.out"
    wait; grep -E '^==' "why-$n-hung.out" | cut -c1-120; grep -A 14 'Thread 1 ' "why-$n-hung.out" | head -n 60 | cut -c1-200
}
page() { local n=$1 lines=$2; shift 2; step "$n" "$lines" "$@" || { grep -q 'not done after\|did not load' "$n.out" && hung "$n" "$@"; }; }
here=file://$PWD
page page 40 "$b" "$here/page.html" page.png 1024 768 60
for j in 1 0; do page loop$j 3 env JSC_useJIT=$j "$b" "$here/loop.html" loop.png 320 240 60; done
step look 12 python3 look.py page.png
page reach 12 "$b" "$here/reach.html" reach.png 1024 768 60
step lookreach 12 python3 look.py reach.png reach
page find 5 "$b" --find the "$here/page.html" find.png 1024 768 60
step lookfind 3 python3 look.py find.png find
page moves 12 "$b" "$here/reach.html#moves" moves.png 1024 768 60
if grep -q 'STEP moves rc [1-9]' steps; then # who switches compositing on?
    sudo apt-get install -y -q bpftrace > bpftrace-install.log 2>&1; p=
    for s in $(nm "$b" | grep -oE '_ZN7WebCore21RenderLayerCompositor(21enableCompositingModeEb|15ensureRootLayerEv|16destroyRootLayerEv|28updateOverflowControlsLayersEv|29cacheAcceleratedCompositingFlagsEv)$' | sort -u); do p="$p uprobe:$b:\"$s\" { printf(\"%s %d $s arg %d\\n\", comm, pid, arg1); print(ustack(perf, 24)); }"; done
    sudo timeout 60 bpftrace -e "$p" > why-moves-trace.out 2>&1 & sleep 12; "$b" "$here/reach.html#moves" again.png 1024 768 30 > again-moves.out 2>&1; sleep 2; sudo pkill bpftrace; wait; rm -f core.*
    echo "== compositing"; wc -l why-moves-trace.out; grep -c 'ensureRootLayer' why-moves-trace.out; head -n 60 why-moves-trace.out | cut -c1-200
fi
confined() { # the page's process seen from outside while a page goes on: its root, its environment, its files, its rights
    TZ=Asia/Kolkata SECRET=kept "$b" "$here/going.html" going.png 640 480 60 > going-page.out 2>&1 & local j=$! w= p r=0
    for i in $(seq 1 50); do sleep 0.1; for p in $(pgrep -f '^WebKitWebProcess'); do w=$p; done; grep -q 'it goes on' going-page.out && break; done
    [ -n "$w" ] || { echo "no page's process"; r=1; }
    echo "root $(sudo readlink "/proc/$w/root")"; echo "environment $(sudo cat "/proc/$w/environ" | wc -c) bytes"; echo "words $(tr '\0' ' ' < "/proc/$w/cmdline")"; sudo ls -l "/proc/$w/fd" | awk 'NR > 1{print "file", $9, $11}'
    sudo grep -E 'Seccomp:|NoNewPrivs|Threads' "/proc/$w/status"
    [ "$(sudo readlink "/proc/$w/root")" = /usr/share/fonts ] && [ "$(sudo cat "/proc/$w/environ" | wc -c)" = 0 ] || r=1
    grep -q SECRET "/proc/$w/cmdline" && { echo "the page is told of SECRET"; r=1; }
    # A terminal that it held it could read as well.
    for p in $(pgrep -f '^WebKit(Web|Network)Process'); do echo "$(tr '\0' ' ' < "/proc/$p/cmdline" | cut -d' ' -f1) $(for i in 0 1 2; do sudo readlink "/proc/$p/fd/$i"; done | sed -E 's/:.*//' | tr '\n' ' ')"; done | sort -u | tee going-ends.out
    [ "$(tr '\n' ',' < going-ends.out)" = "WebKitNetworkProcess /dev/null pipe pipe ,WebKitWebProcess /dev/null pipe pipe ," ] || { echo "a child holds something else as its three standard files"; r=1; }
    wait $j || r=1; cat going-page.out; grep -q '"zone":"Asia/' going-page.out || { echo "not the browser's time zone"; r=1; }
    return $r; }
step confined 40 confined
words() { # a child that writes to its user's terminal: a title, a false question, a line without an end, and more than anybody reads
    { echo '#!/bin/bash'; echo "printf 'plain words\\n\\033]0;title\\007\\rPassword: \\n'"; echo "head -c 1000 /dev/zero | tr '\\0' x; echo"; echo "yes 'a flood of words' | head -n 100000; exec sleep 3"; } > liar.sh
    chmod +x liar.sh; cat liar.sh; "$b" --program ./liar.sh "$here/page.html" words.png 320 240 4 > words.txt 2>&1
    local r=0 n; n=$(wc -c < words.txt); echo "$n bytes, $(wc -l < words.txt) lines"; cut -c1-100 words.txt | sort | uniq -c | sort -rn | head -n 12
    grep -qE '^WebKit(Web|Network)Process [0-9]+: plain words$' words.txt || { echo "the child's words are not there, or nameless"; r=1; }
    grep -qF ': ?]0;title??Password: ' words.txt || { echo "the false question did not come over as text"; r=1; }
    if LC_ALL=C grep -q '[^[:print:]]' words.txt; then echo "something that is no text"; r=1; fi
    if ! grep -qE '^WebKitWebProcess [0-9]+: x{100}' words.txt || [ "$(grep x words.txt | awk '{ if (length($0) > 440) print }' | wc -l)" != 0 ]; then echo "the long line is not cut"; r=1; fi
    grep -q 'it has said enough' words.txt || { echo "no end to the flood"; r=1; }
    [ "$n" -lt 2000000 ] || { echo "too many words"; r=1; }
    return $r; }
step words 40 words
files() { # the same script in four places, two of them none of the page's business
    local o; o=$(mktemp -d /tmp/pp-outside.XXXXXX); mkdir -p files/files-below; cp files.html files/
    for p in files/files-beside.js files/files-below/there.js files-up.js "$o/outside.js"; do echo 'window.wasRead = (window.wasRead || 0) + 1;' > "$p"; done
    "$b" "$here/files/files.html?outside=file://$o/outside.js" files.png 320 240 60; }
step files 5 files
step filesright 5 grep -F '{"beside":"read","below":"read","outside":"refused","up":"refused"}' files.out
step keeptest 60 env TRUST=1 bash keeptest.sh "$b" keep
for f in keep/*.out keep/server.log keep/files.txt; do echo "== $f"; tail -n 25 "$f" | cut -c1-200; done > keep.out
# A server that is not ours is told nothing of whose browser this is.
page real 5 "$b" --agent "Mozilla/5.0 (X11; Linux aarch64) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/60.5 Safari/605.1.15" https://example.com/ real.png 1024 768 60
# Every page's process above had to leave the host's root and to find its fonts.
step rooted 5 sh -c '! grep -l -E "keeps the host.s root|has no fonts|pages have no fonts|did not take its rules" *.out keep/*.out'
exit 0
