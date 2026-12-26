#!/bin/bash
# confinetest.sh PROGRAM DIR: how the engine's processes are born, seen from outside on a Linux host. A page's process has no root of its user's, no
# environment, no terminal and no descriptor that ProcessStart.h does not name; it knows the browser's time zone and finds its fonts. What a child
# says comes over as text, cut. A page reads the files beside and below it and no others. DIR (new) holds everything; the pages lie beside this script
# or one directory above. One line "CONFINE ok|RED what" per check; CONFINE END with the number of reds on every way out. Reads other processes' /proc through sudo.
set -uo pipefail
b=$1; here=$(cd "$(dirname "$0")" && pwd); mkdir "$2" || exit 1; d=$(cd "$2" && pwd); red=0; page=
trap '[ -z "$page" ] || kill "$page" 2> /dev/null; echo "CONFINE END $red red"' EXIT
say() { if [ "$1" = 0 ]; then echo "CONFINE ok $2"; else echo "CONFINE RED $2"; red=$((red+1)); fi; }
title() { grep -oE 'its title is ".*' "$1" | tail -n 1 | sed -E 's/^its title is "//; s/"$//'; }
place() { [ -f "$here/$1" ] && echo "$here/$1" || echo "$here/../$1"; }
cp "$(place going.html)" "$d/"; mkdir -p "$d/files/files-below" "$d/outside"; cp "$(place files.html)" "$d/files/"; cd "$d" || exit 1

# A page that goes on for six seconds, and its two processes meanwhile.
TZ=Asia/Kolkata LANG=C.UTF-8 SECRET=kept "$b" "file://$d/going.html" going.png 640 480 60 > going.out 2>&1 & page=$!
for _ in $(seq 100); do grep -q 'it goes on' going.out && break; sleep .1; done; grep -q 'it goes on' going.out; say $? "a page goes on"
its() { pgrep -P "$page" -f "^$1 " | head -n 1; } # the process of that name among the browser's children
web=$(its WebKitWebProcess); net=$(its WebKitNetworkProcess); [ -n "$web" ] && [ -n "$net" ]; say $? "it has a page's process ($web) and a network's ($net)"
root=$(sudo readlink "/proc/$web/root"); [ "$root" = /usr/share/fonts ]; say $? "the page's root is the fonts' directory: $root"
n=$(sudo cat "/proc/$web/environ" | wc -c); [ "$n" = 0 ]; say $? "the page's environment has $n bytes"
words=$(tr '\0' ' ' < "/proc/$web/cmdline"); echo "$words"; [[ $words == *"TZ=Asia/Kolkata"* && $words == *"WTF_numberOfProcessorCores="* && $words != *SECRET* ]]; say $? "it is told what the engine reads and no more"
[[ $(sudo tr '\0' ' ' < "/proc/$page/environ") == *SECRET=kept* ]]; say $? "the control: the browser has its user's environment"
n=$(sudo cat "/proc/$net/environ" | wc -c); [ "$n" = 0 ]; say $? "the network's environment has $n bytes"
root=$(sudo readlink "/proc/$net/root"); [ "$root" = "/tmp/no-root-$(id -u)" ]; say $? "the network's root is one of its own: $root"
has=$(sudo find "/proc/$net/root/" -mindepth 1 -maxdepth 1 -printf '%f\n' 2> /dev/null | sort | tr '\n' ' '); [ "$has" = "etc tmp " ]; say $? "and has nothing but its places: $has"
has=$(sudo find "/proc/$net/root/etc" -mindepth 1 -maxdepth 1 -printf '%f\n' 2> /dev/null | sort | tr '\n' ' '); [[ $has == *ssl* && $has != *passwd* ]]; say $? "in etc: $has"
for p in "$web" "$net"; do
    for i in 0 1 2; do sudo readlink "/proc/$p/fd/$i" | sed -E 's/:.*//'; done | tr '\n' ' ' > "ends-$p"
    [ "$(cat "ends-$p")" = "/dev/null pipe pipe " ]; say $? "the three standard files of $p: $(cat "ends-$p")"; done
wait "$page"; r=$?; page=; [ $r = 0 ]; say $? "the page ended with $r"; t=$(title going.out); echo "$t"
python3 - "$t" <<'PY'; say $? "zone, processors, random numbers and fonts are there"
import json, os, sys
try: t = json.loads(sys.argv[1])
except ValueError: sys.exit("no answer")
wrong = [what for what, ok in {
    "zone": t["zone"].startswith("Asia/"), "processors": t["processors"] >= 1, "random": t["random"] > 200,
    "mono": t["mono"][0] == t["mono"][1] > 0, "sans": t["sans"][0] < t["sans"][1], "serif": t["serif"] != t["sans"]}.items() if not ok]
sys.exit(f"wrong: {wrong}" if wrong else 0)
PY
! grep -hE "keeps the host.s root|has no fonts|have no fonts|did not take its rules|root is not as it should be" going.out; say $? "both gave up the host's root, and the page took its fonts"

# A child that writes for its user's terminal: a title, a false question, a line without an end, and more than anybody reads.
cat > liar.sh <<'SH'
#!/bin/bash
printf 'plain words\n\033]0;title\007\rPassword: \n'
head -c 1000 /dev/zero | tr '\0' x; echo
yes 'a flood of words' | head -n 100000
exec sleep 3
SH
chmod +x liar.sh; "$b" --program ./liar.sh "file://$d/going.html" words.png 320 240 4 > words.out 2>&1
grep -qE '^WebKitWebProcess [0-9]+: plain words$' words.out; say $? "a child's words are shown behind its name"
grep -qF ': ?]0;title??Password: ' words.out && ! LC_ALL=C grep -q '[^[:print:]]' words.out; say $? "they are text, whatever they were"
grep -qE '^WebKitWebProcess [0-9]+: x{100}' words.out && [ "$(grep x words.out | awk 'length($0) > 440' | wc -l)" = 0 ]; say $? "a long line is cut"
n=$(wc -c < words.out); grep -q 'it has said enough' words.out && [ "$n" -lt 2000000 ]; say $? "and there is an end to them ($n bytes)"

# The same script in four places, two of them none of the page's business.
for p in files/files-beside.js files/files-below/there.js files-up.js outside/outside.js; do echo 'window.wasRead = true;' > "$p"; done
right='{"beside":"read","below":"read","outside":"refused","up":"refused"}'
"$b" "file://$d/files/files.html?outside=file://$d/outside/outside.js" files.png 320 240 60 > files.out 2>&1
t=$(title files.out); [ "$t" = "$right" ]; say $? "a local page's files: $t"
# The one that reads them for it ends, and another takes its place.
"$b" "file://$d/files/files.html?after=5000&outside=file://$d/outside/outside.js" again.png 320 240 60 > again.out 2>&1 & page=$!
for _ in $(seq 100); do grep -q 'it goes on' again.out && break; sleep .1; done
net=$(its WebKitNetworkProcess); [ -n "$net" ] && kill -9 "$net"; say $? "the network's process ends under a page ($net)"
wait "$page"; page=; t=$(title again.out); [ "$t" = "$right" ]; say $? "the next one reads the same files: $t"
exit $((red > 0))
