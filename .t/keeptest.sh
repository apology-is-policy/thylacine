#!/bin/bash
# keeptest.sh PROGRAM DIR [LOADS]: what a page leaves behind is found again by the next run, all of it under HOME, and nothing without one. DIR (new) holds everything; keepserve.py and
# sites.html lie beside this script, keep.html, keepworker.js and hold.html there or one directory above. One line "KEEP ok|RED what" per check; KEEP END with the number of reds on every way out. PROGRAM takes `--keep URL OUT.png W H SECONDS`.
set -uo pipefail
b=$1; here=$(cd "$(dirname "$0")" && pwd); mkdir "$2" || exit 1; d=$(cd "$2" && pwd); red=0; srv=
trap '[ -z "$srv" ] || kill "$srv"; echo "KEEP END $red red"' EXIT
say() { if [ "$1" = 0 ]; then echo "KEEP ok $2"; else echo "KEEP RED $2"; red=$((red+1)); fi; }
mkdir "$d/www" "$d/home" "$d/cwd"; pages=$here; [ -f "$pages/keep.html" ] || pages=$here/..; cp "$pages/keep.html" "$pages/keepworker.js" "$pages/hold.html" "$here/sites.html" "$d/www/"; cd "$d/cwd" || exit 1
KEEPLOG="$d/logs/lib/webkit/kept/data/cookies/cookies.db-wal" python3 "$here/keepserve.py" "$d/www" 8731 8732 "$d/own.crt" > "$d/server.log" 2>&1 & srv=$!
for _ in $(seq 100); do grep -q SERVING "$d/server.log" && break; sleep .1; done; grep -q SERVING "$d/server.log"; say $? "the server is up"
u=http://127.0.0.1:8731/keep.html?served
# The network's process may write for some seconds after the program has ended: nothing is looked at before it is gone.
gone() { local i; for i in $(seq 80); do pgrep -f '^WebKit(Network|Web)Process ' > /dev/null || return 0; sleep .1; done; say 1 "$1: a process is left 8 seconds after the end"; }
run() { local n=$1 want=$2; shift 2; "$@" > "$d/$n.out" 2>&1; gone "$n"; grep -qF "its title is \"$want\"" "$d/$n.out"; say $? "$n: wanted \"$want\", got $(grep -oE 'its title is ".*|did not load.*|not done after.*' "$d/$n.out" | head -n 1 | cut -c1-200)"; }
# Whom a server is told it talks to: the port, or what the caller says instead, and the page's own requests say the same.
own="Mozilla/5.0 (Thylacine; aarch64) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/60.5 Safari/605.1.15"
run agent-own "agent: $own true $own" "$b" "${u%keep.html*}agent" "$d/agent-own.png" 320 240 60
run agent-told "agent: Plain/1 (none) true Plain/1 (none)" "$b" --agent "Plain/1 (none)" "${u%keep.html*}agent" "$d/agent-told.png" 320 240 60
run first "keep: first" env HOME="$d/home" "$b" --keep "$u" "$d/first.png" 640 480 60
old=$d/home/lib/webkit/kept/cache/AlternativeServices
[ -d "$d/home/lib/webkit/kept" ] && [ ! -e "$old" ]
say $? "an HTTP visit leaves no Alt-Svc cache directory"
mkdir -p "$old" && echo old > "$old/altsvc-cache.txt" && echo old > "$old/left.tmp"
say $? "the earlier browser left an Alt-Svc list and a temporary file"
run again "keep: again" env HOME="$d/home" "$b" --keep "$u" "$d/again.png" 640 480 60
[ ! -e "$old" ]
say $? "the next visit clears the old Alt-Svc directory"
run third "keep: again" env HOME="$d/home" "$b" --keep "$u" "$d/third.png" 640 480 60
# One after the other without a pause: the first one's network process is still there, and has every file to itself.
mkdir "$d/once"; for n in 1 2; do env HOME="$d/once" "$b" --keep "$u" "$d/once$n.png" 640 480 60 > "$d/once$n.out" 2>&1; done; gone once
grep -qF 'its title is "keep: first"' "$d/once1.out" && grep -qF 'its title is "keep: again"' "$d/once2.out"; say $? "two at once: $(grep -hoE 'its title is ".*|did not load.*|not done after.*' "$d/once1.out" "$d/once2.out" | tr '\n' ' ')"
# Two side by side. One that keeps nothing is in nobody's way; of two that keep, the second one keeps nothing, says so, and does the first one's files no harm.
beside() { # name, title wanted, options of the one that is there already
    local n=$1 want=$2 p i; shift 2; env HOME="$d/home" "$b" "$@" "${u%keep.html*}hold.html" "$d/$n-held.png" 320 240 90 > "$d/$n-held.out" 2>&1 & p=$!
    for i in $(seq 300); do grep -q 'it goes on' "$d/$n-held.out" && break; sleep .1; done; grep -q 'it goes on' "$d/$n-held.out"; say $? "$n: the first one is there"
    env HOME="$d/home" "$b" --keep "$u" "$d/$n.png" 640 480 60 > "$d/$n.out" 2>&1; kill -9 $p; wait $p 2> /dev/null; gone "$n"
    grep -qF "its title is \"$want\"" "$d/$n.out"; say $? "$n: wanted \"$want\", got $(grep -oE 'its title is ".*|did not load.*|not done after.*' "$d/$n.out" | head -n 1)"
}
beside private "keep: again"; ! grep -q 'is kept: ' "$d/private.out"; say $? "beside a private one everything is kept"
# One that was killed left its directory, and the next one that keeps nothing (the second below) clears it away.
left=$(ls -dA /tmp/WebKit-*/ 2> /dev/null | tr '\n' ' '); [ -n "$left" ]; say $? "the control: a killed private browser left $left"
beside second "keep: first" --keep; grep -q 'is kept: .*/lock: another browser holds it' "$d/second.out"; say $? "the second one says that it keeps nothing"
left=$(ls -dA /tmp/WebKit-*/ 2> /dev/null | tr '\n' ' '); [ -z "$left" ]; say $? "and it cleared away what the killed one had left: $left"
run fourth "keep: again" env HOME="$d/home" "$b" --keep "$u" "$d/fourth.png" 640 480 60
# A file that cannot be opened is not a broken one: it stays.
cp -R "$d/home" "$d/shut"; c="$d/shut/lib/webkit/kept/data/cookies/cookies.db"; was=$(cksum < "$c"); chmod 0 "$c"; env HOME="$d/shut" "$b" --keep "$u" "$d/shut.png" 640 480 60 > "$d/shut.out" 2>&1; gone shut; chmod 600 "$c"
[ "$(cksum < "$c")" = "$was" ] && grep -q 'cookies of this session are not kept' "$d/shut.out"; say $? "cookies that cannot be read stay: $(grep -oE 'its title is ".*|The cookies of.*' "$d/shut.out" | tr '\n' ' ')"
# Without --keep the session is a private one, and those keep no Blob in a database (webkit.org/b/156347); everything else is there.
run passing "keep: blob was not written: Error preparing Blob/File data to be stored in object store" env HOME="$d/home" "$b" "$u" "$d/passing.png" 640 480 60
run homeless "keep: first" env -u HOME "$b" --keep "$u" "$d/homeless.png" 640 480 60
run homeless-again "keep: first" env -u HOME "$b" --keep "$u" "$d/homeless2.png" 640 480 60
[ -s "$d/home/lib/webkit/kept/data/cookies/cookies.db" ]; say $? "the cookies lie in lib/webkit/kept/data/cookies/cookies.db"
mkdir "$d/frames"; run frames "frames: one.localhost two.localhost" env HOME="$d/frames" "$b" --keep http://127.0.0.1:8731/frames "$d/frames.png" 320 240 60
run frames-homeless "frames: one.localhost two.localhost" env -u HOME "$b" --keep http://127.0.0.1:8731/frames "$d/frames2.png" 320 240 60
left=$(ls -dA /tmp/WebKit* /tmp/Blob* 2> /dev/null | tr '\n' ' '); [ -z "$left" ]; say $? "nothing is left in /tmp: $left"
left=$(ls -A "$d/cwd" | tr '\n' ' '); [ -z "$left" ]; say $? "nothing is left where the program was started: $left"
other=$(cd "$d/home" && find . -mindepth 1 -maxdepth 2 ! -path ./lib ! -path ./lib/webkit | tr '\n' ' '); [ -z "$other" ]; say $? "nothing else is in the home: $other"
mode=$(stat -c %a "$d/home/lib/webkit" 2> /dev/null || stat -f %Lp "$d/home/lib/webkit"); [ "$mode" = 700 ]; say $? "the directory of the data is closed to others: $mode"
# One site's cookies and another site's page: none that says SameSite (nor one that says nothing) goes along, but for the walk to the site itself.
mkdir "$d/sites"; o=http://localhost:8731 t=http://127.0.0.1:8731
run sites-own "sites: own lax none odd plain strict written, omitted nothing, script ended lax none odd plain strict written" env HOME="$d/sites" "$b" --keep "$o/sites.html" "$d/sites1.png" 640 480 60
run sites-other "sites: asked none, then latenone none, omit nothing, same-origin nothing, custom nothing, moved latenone none, framed latenone none" env HOME="$d/sites" "$b" --keep "$t/sites.html" "$d/sites2.png" 640 480 60
run sites-walk "saw: latenone lax none odd plain" env HOME="$d/sites" "$b" --keep "$t/hop?$o/saw" "$d/sites3.png" 640 480 60
run sites-direct "saw: latenone lax none odd plain strict written" env HOME="$d/sites" "$b" --keep "$o/saw" "$d/sites4.png" 640 480 60
mkdir "$d/behind"; run behind "behind: 1, refused, 2" env HOME="$d/behind" "$b" --keep http://127.0.0.1:8731/behind "$d/behind.png" 320 240 60
mkdir "$d/lines"; run lines "lined: nothing planted, legacy=� near=1 script=kůň server=žluť, script legacy=ü near=1 script=kůň server=žluť" env HOME="$d/lines" "$b" --keep "$o/lines" "$d/lines.png" 320 240 60
mkdir "$d/named"; run named "saw: domain max-age path secure" env HOME="$d/named" "$b" --keep "$o/named" "$d/named.png" 320 240 60
mkdir "$d/sockets"; run sockets "sockets: went script=kůň, then first=1 script=kůň second=žluť" env HOME="$d/sockets" "$b" --keep "$o/sockets" "$d/sockets.png" 320 240 60
run turned "turned: plain" "$b" "$o/turn" "$d/turned.png" 320 240 60
mkdir "$d/flood"; run flood "flood: done" env HOME="$d/flood" "$b" --keep "$o/flood" "$d/flood.png" 320 240 60
n=$(python3 -c 'import sqlite3,sys; c=[r[0] for r in sqlite3.connect(sys.argv[1]).execute("SELECT name FROM Cookie")]; print(len(c), "f399" in c, "f0" in c)' "$d/flood/lib/webkit/kept/data/cookies/cookies.db" 2>&1 | tail -n 1); [ "$n" = "180 True False" ]; say $? "of 400 cookies of one site the newest 180 stay: $n"
env HOME="$d/home" "$b" https://127.0.0.1:8732/keep.html "$d/unknown.png" 640 480 60 > "$d/unknown.out" 2>&1
grep -q 'the page did not load: .' "$d/unknown.out" && [ ! -e "$d/unknown.png" ]; say $? "a certificate nobody vouches for is refused: $(grep -E 'did not load|title is' "$d/unknown.out" | head -n 1 | cut -c1-200)"
if [ "${TRUST:-0}" = 1 ]; then # a throwaway machine: the certificate is vouched for from here on, and the names below lead here
    sudo cp "$d/own.crt" /usr/local/share/ca-certificates/keeptest.crt && sudo update-ca-certificates > /dev/null 2>&1 && echo "127.0.0.1 strict.test www.strict.test other.test other.te github.io customer.github.io $(for i in $(seq 0 69); do printf 'h%s.strict.test p%s.part.strict.test ' $i $i; done)" | sudo tee -a /etc/hosts > /dev/null; say $? "the machine vouches for the certificate"
    H="$d/hsts"; mkdir "$H"
    how() { run "$1" "how: $2" env HOME="$H" "$b" --keep "$3" "$d/$1.png" 320 240 60; }
    how hsts-before http http://strict.test:8731/how
    how hsts-set https "https://strict.test:8732/how?set"
    [ -s "$H/lib/webkit/kept/cache/HSTS/hsts.txt" ] || { find "$H" | sed "s#^$H#HSTS #"; cp -R "$H" "$H.why"; env HOME="$H.why" strace -f -s 200 -e trace=openat,mkdir,mkdirat,rename,renameat,renameat2,unlink,unlinkat,recvfrom,read -o "$d/hsts.strace" "$b" --keep "https://strict.test:8732/how?set" "$d/why.png" 320 240 60; grep -n "HSTS\|hsts" "$d/hsts.strace" | cut -c1-260 | head -n 30; }
    how hsts-kept https http://strict.test:8732/how
    how hsts-below https http://www.strict.test:8732/how
    how hsts-other http http://other.test:8731/how
    # Sent on by another website: the page is a page of the one that promised, from then on.
    how hsts-hop https "http://other.test:8731/hop?http://strict.test:8732/how"
    grep -q '^strict.test [0-9]* [0-9]* 1$' "$H/lib/webkit/kept/cache/HSTS/hsts.txt"; say $? "the host stands in lib/webkit/kept/cache/HSTS/hsts.txt"
    how hsts-forget https "https://strict.test:8732/how?forget"
    how hsts-after http http://strict.test:8731/how
    ends() { cut -d' ' -f2 "$H/lib/webkit/kept/cache/HSTS/hsts.txt"; }
    how hsts-short https "https://strict.test:8732/how?short"; was=$(ends); sleep 12
    how hsts-renewed https "https://strict.test:8732/how?short"; is=$(ends); [ "${is:-0}" -gt "${was:-0}" ]; say $? "a second visit moves the end of a short promise: $was, $is"
    how hsts-forgotten https "https://strict.test:8732/how?forget"
    guard() { run "$1" "guard: $2" env HOME="$H" "$b" --keep "$3" "$d/$1.png" 320 240 60; }
    guard guard-set nothing "https://strict.test:8732/guard?secure"
    guard guard-try nothing "http://www.strict.test:8731/guard?plain"
    guard guard-kept "guard=1" https://www.strict.test:8732/guard
    # other.te is another site than other.test, though the one's name begins with the other's.
    guard prefix-set nothing "http://other.test:8731/guard?mine"
    guard prefix-try nothing "http://other.te:8731/guard?foreign"
    guard prefix-kept "guard=1" http://other.test:8731/guard
    # github.io is a public suffix: its own host keeps cookies like any other, and shares none with the sites below it.
    guard suffix-set nothing "http://github.io:8731/guard?suffix"
    guard suffix-below nothing "http://customer.github.io:8731/guard?customer"
    run suffix-own "saw: asked own" env HOME="$H" "$b" --keep http://github.io:8731/saw "$d/suffix1.png" 320 240 60
    run suffix-theirs "saw: mine" env HOME="$H" "$b" --keep http://customer.github.io:8731/saw "$d/suffix2.png" 320 240 60
    # Over https and with "no-store" a page is not kept as it was: the way back has to send the form again, once the cache alone has had nothing.
    run posted "posted: 2 times, a=1" env HOME="$H" "$b" --keep https://strict.test:8732/form "$d/posted.png" 320 240 60
    [ "$(grep -cE 'a load was called off|a form is sent again' "$d/posted.out")" = 2 ]; say $? "the cache alone was asked first, and the browser before the form went out again"
    run crowd "crowd: done" env HOME="$H" "$b" --keep "https://h0.strict.test:8732/crowd?0" "$d/crowd.png" 320 240 60
    n=$(grep -c 'strict.test ' "$H/lib/webkit/kept/cache/HSTS/hsts.txt"); [ "$n" = 64 ]; say $? "of one site's seventy hosts 64 are in the list: $n"
    H="$d/part"; mkdir "$H"; how part-set https "https://strict.test:8732/how?set"
    run part "part: done" env HOME="$H" "$b" --keep "https://p0.part.strict.test:8732/part?0" "$d/part.png" 320 240 60
    n=$(grep -c 'part.strict.test ' "$H/lib/webkit/kept/cache/HSTS/hsts.txt"); grep -q '^strict.test ' "$H/lib/webkit/kept/cache/HSTS/hsts.txt" && [ "$n" = 32 ]; say $? "seventy hosts below one name of a site leave the site's own promise alone: $n"
    mkdir "$d/logs"; run logs "logs: short" env HOME="$d/logs" "$b" --keep "https://strict.test:8732/logs?secure" "$d/logs.png" 320 240 60
fi
(cd "$d/home" && find . -type f | head -n 40 | tr '\n' '\0' | xargs -0 ls -la | cut -c1-160) > "$d/files.txt"
exit $((red > 0))
