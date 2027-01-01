#!/bin/bash
# littertest.sh PROGRAM DIR [LEG...]: what a browser makes of the directory of one that was killed, on a Linux host. The network's process that wrote there
# may have been anybody's, so it may hold more names than are read at once, links that lead out, and directories in directories without end. One line
# "LITTER ok|RED leg: what" for each leg; LITTER END with the number of reds on every way out. No other browser may run beside it: /tmp is everybody's.
set -uo pipefail
b=$1; mkdir "$2" || exit 1; d=$(cd "$2" && pwd); shift 2; only=" $* "; red=0; left=
trap '[ -z "$left" ] || rm -rf "$left"; echo "LITTER END $red red"' EXIT
say() { if [ "$1" = 0 ]; then echo "LITTER ok $2"; else echo "LITTER RED $2"; red=$((red+1)); fi; }
wanted() { [ "$only" = "  " ] || [[ $only == *" $1 "* ]]; }
echo '<!DOCTYPE html><title>here</title>' > "$d/page.html"
gone() { local _; for _ in $(seq 80); do pgrep -f '^WebKit(Network|Web)Process ' > /dev/null || return 0; sleep .1; done; return 1; }
run() { local n=$1; shift; timeout 60 "$@" "file://$d/page.html" "$d/$n.png" 320 240 30 > "$d/$n.out" 2>&1; gone && grep -qF 'its title is "here"' "$d/$n.out"; }
litter() { # directory, many|deep
    mkdir -p "$d/outside" "$1"; echo word > "$d/outside/witness"
    python3 - "$1" "$2" "$d/outside" <<'PY'
import os,sys
top,kind,outside=sys.argv[1:]
if kind=='many':
    os.makedirs(top+'/files/inner')
    for i in range(2500): open(f'{top}/files/{i}','w').close()
    for place in 'files','files/inner': os.symlink(outside,f'{top}/{place}/link'); os.symlink(outside+'/witness',f'{top}/{place}/other')
else:
    at=os.open(top,os.O_RDONLY)
    for _ in range(300):
        os.mkdir('d',dir_fd=at); there=os.open('d',os.O_RDONLY,dir_fd=at); os.close(at); at=there
PY
}
names() { find "$1" 2> /dev/null | wc -l; }
if wanted many; then
    left=$(mktemp -d /tmp/WebKit-XXXXXX); : > "$left/lock"; litter "$left" many; was=$(names "$left")
    run many "$b"; r=$?; [ $r = 0 ] && [ "$was" = 2508 ] && [ ! -e "$left" ] && [ "$(cat "$d/outside/witness")" = word ]
    say $? "many: of $was names $(names "$left") are left, and $(find "$d/outside" -type f | wc -l) of 1 where a link led; the page: $r"; rm -rf "$left"; left=
fi
if wanted deep; then
    left=$(mktemp -d /tmp/WebKit-XXXXXX); : > "$left/lock"; litter "$left" deep; was=$(names "$left")
    run deep "$b"; r=$?; [ $r = 0 ] && [ "$was" = 302 ] && [ "$(names "$left")" = 302 ] && [ -e "$left/lock" ]
    say $? "deep: what goes down without end stays, and its lock with it: $(names "$left") of $was; the page: $r"; rm -rf "$left"; left=
fi
# What cannot be cleared away is given to nobody again.
if wanted next; then
    mkdir -m 700 -p "$d/home/lib/webkit"; t=$d/home/lib/webkit/tmp; litter "$t" deep; : > "$d/watch"
    (while [ -e "$d/watch" ]; do [ ! -d "$t"1 ] || { : > "$d/seen"; break; }; sleep .02; done) & watch=$!
    run next env HOME="$d/home" "$b" --keep; r=$?; rm -f "$d/watch"; wait $watch
    [ $r = 0 ] && [ -e "$d/seen" ] && [ ! -e "$t"1 ] && [ "$(names "$t")" = 301 ]
    say $? "next: the new browser's files lay beside it: $([ -e "$d/seen" ] && echo yes || echo no); $(names "$t") of 301 names stay, of its own $(names "$t"1); the page: $r"
fi
if wanted altsvc; then
    root=$d/old/lib/webkit
    old=$root/kept/cache/AlternativeServices
    mkdir -p "$old/nested.tmp" "$d/neighbour"
    echo word > "$d/neighbour/kept.tmp"
    echo word > "$old/nested.tmp/kept.tmp"
    echo word > "$old/notes"
    echo old > "$old/altsvc-cache.txt"
    ln -s "$d/neighbour/kept.tmp" "$old/link.tmp"
    python3 - "$old" <<'END'
from pathlib import Path
import sys
for i in range(1001):
    (Path(sys.argv[1]) / f'{i:040d}.tmp').touch()
END
    was=$(names "$old")
    run private-alt env HOME="$d/old" "$b"; r=$?
    [ "$r" = 0 ] && [ "$was" = 1007 ] && [ "$(names "$old")" = "$was" ] && [ -f "$old/altsvc-cache.txt" ] && [ -L "$old/link.tmp" ]
    say $? "altsvc: private leaves the old cache alone, the page: $r"
    run locked-alt flock -n -o "$root/lock" env HOME="$d/old" "$b" --keep; r=$?
    [ "$r" = 0 ] && [ "$(names "$old")" = 1007 ] && [ -f "$old/altsvc-cache.txt" ] && [ -L "$old/link.tmp" ] && grep -q 'another browser holds it' "$d/locked-alt.out"
    say $? "altsvc: only the store owner cleans, the page: $r"
    run altsvc env HOME="$d/old" "$b" --keep; r=$?
    [ "$r" = 0 ] && [ "$(names "$old")" = 4 ] && [ "$(cat "$old/notes")" = word ] &&
        [ "$(cat "$old/nested.tmp/kept.tmp")" = word ] && [ "$(cat "$d/neighbour/kept.tmp")" = word ]
    say $? "altsvc: only the list and temporary names go, the page: $r"
fi
if wanted altsvc-link; then
    top=$d/linked/lib/webkit/kept/cache
    mkdir -p "$top" "$d/beside"
    echo word > "$d/beside/altsvc-cache.txt"
    echo word > "$d/beside/kept.tmp"
    ln -s "$d/beside" "$top/AlternativeServices"
    run altsvc-link env HOME="$d/linked" "$b" --keep; r=$?
    [ "$r" = 0 ] && [ -L "$top/AlternativeServices" ] && [ "$(cat "$d/beside/altsvc-cache.txt")" = word ] &&
        [ "$(cat "$d/beside/kept.tmp")" = word ]
    say $? "altsvc-link: a directory link is never followed, the page: $r"
fi
exit 0
