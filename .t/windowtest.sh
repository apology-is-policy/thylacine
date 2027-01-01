#!/bin/bash
# windowtest.sh BOOSTY PAGEPAINT DIR: the browser's window on a Linux machine, where it is drawn on paper (usr/boosty/PaperScreen.cpp): each run is one browser and
# a script of what its user does. window.html says in its title what reached it, and a step "title" waits for that. DIR is new; it gets the pictures and each run's words.
# With ONLY="run run" these alone. With FORGED=1 also those in which a page's process says what no page can (forged.html): for a browser of windowplanted.sh only.
set -uo pipefail
boosty=$1 pagepaint=$2; here=$(cd "$(dirname "$0")" && pwd); mkdir "$3" || exit 1; cd "$3" || exit 1; out=$PWD; red=0
# What the paste pages wrote down, when something is red.
shown() { [ "$red" = 0 ] || [ ! -s "$out/said.txt" ] || cut -c1-6000 "$out/said.txt" | sed 's/^/SAID /'; }
say() { if [ "$1" = 0 ]; then echo "WINDOW ok $2"; else echo "WINDOW RED $2"; red=$((red + 1)); fi; }
export HOME=$out/home; mkdir "$HOME"; ulimit -c unlimited; echo "open files: $(ulimit -Sn), at most $(ulimit -Hn)"
page=$here/window.html same=$here/page.html; [ -f "$same" ] || same=$here/../page.html
names=
run() { # NAME ARGUMENT...: the steps come on stdin
    names="$names $1"; cat > "$1.steps"; printf '%s\n' "${@:2}" > "$1.arguments"
}
one() { # each run is a browser of its own, with a home of its own
    local name=$1 r=0; case $name in forged-*) export BOOSTY_TAKEN=1;; offers-*) export BOOSTY_OFFERS=1;; late-*) export BOOSTY_PLANTED=${BOOSTY_PLANTED:+$BOOSTY_PLANTED,}900;; saves-short|saves-short-worker*|saves-short-made) trap '' XFSZ; ulimit -f 65537;; saves-late) export LD_PRELOAD=$PWD/late.so LATE=/file-;; saves-late-far) export LD_PRELOAD=$PWD/late.so LATE=/.boosty-;; saves-no-lock) export LD_PRELOAD=$PWD/late.so NO_LOCK=/.boosty-;; saves-far-ends) export LD_PRELOAD=$PWD/late.so SLOW=/.boosty-;; gives-late) export LD_PRELOAD=$PWD/late.so LATE=/give-;; gives-late-close) export LD_PRELOAD=$PWD/late.so LATE_CLOSE=/give-;; esac; mkdir -p "home-$name"; mapfile -t arguments < "$name.arguments"; [ -n "${arguments[0]}" ] || arguments=()
    export HOME=$PWD/home-$name; local alone=(); case $name in saves-secure|saves-chunked-secure|sockets-secure|sockets-secure-sends) export -p > "alone-$name.env"; alone=(sudo -n unshare -m bash alone.sh "$roots" "$(id -u)" "$(id -g)" "alone-$name.env" "$own_curl" "$curls");; esac
    timeout 150 "${alone[@]}" "$boosty" "${arguments[@]}" < "$name.steps" > "$name.out" 2> "$name.err" || r=$?; echo "$r" > "$name.rc"
}
export -f one; export boosty
# A browser that believes one more server than the machine does: its list lies over the machine's in a view of the files that nobody else has. So does
# the libcurl.so.4 that BOOSTY_CURL names, over the machine's: curl 8.5 takes a secure line that ends without its last word for a whole one, and the
# curl that Thylacine has (CURL_VER in tools/build.sh) calls it an error. Without BOOSTY_CURL the faults 315 and 356 go unseen.
export own_curl=${BOOSTY_CURL:-} curls=; [ -z "$own_curl" ] || curls=$(realpath "$(ldd "$boosty" | sed -nE 's/^[[:space:]]*libcurl\.so\.4 => ([^ ]+) .*$/\1/p')")
[ -n "$own_curl" ] && echo "secure lines: $own_curl over $curls" || echo "secure lines: the machine's own curl"
cat > alone.sh <<'ALONE'
mount --bind roots.crt "$1" || exit 1
[ -z "$5" ] || mount --bind "$5" "$6" || exit 1
exec setpriv --reuid "$2" --regid "$3" --init-groups bash -c '. "./$4"; shift 6; exec "$@"' - "$@"
ALONE
# Places in the window: the page begins at line 62. Keys are named by their evdev place: 28 enter, 14 backspace, 15 tab, 1 escape, 102 home, 105 left, 107 end.
# Modifiers: 1 shift, 2 control, 4 alt.

run empty <<'STEPS'
still
title New page
shot empty.png
whole
STEPS

run same "$same" <<'STEPS'
size 1024 830
title pagepaint
still
shot same.png
whole
STEPS

run typing "$page" <<'STEPS'
title the window's page
click 100 97
type hello
title one: hello
key 14 8 0
title one: hell
key 102 0 0
type X
title one: Xhell
key 107 0 1
type Y
title one: XY
key 44 26 2
title one: Xhell
key 30 1 2
type grüße 漢字 🐾
title one: grüße 漢字 🐾
key 15 9 0
type first
key 28 13 0
type second
title many: first|second
key 103 0 0
key 102 0 0
type 0
title many: 0first|second
still
shot typing.png
# A window without the keys has no caret that blinks while its picture is compared.
focus 0
still
whole
STEPS

run keys "file://$page#keys" <<'STEPS'
title the window's page
click 600 500
key 30 97 0
title down KeyA a 65
key 30 65 1
title down KeyA A 65 shift
key 15 9 0
title down Tab Tab 9
key 59 0 0
title down F1 F1 112
key 48 2 2
title down KeyB b 66 ctrl
key 105 0 0
title down ArrowLeft ArrowLeft 37
STEPS

run ups "file://$page#ups" <<'STEPS'
title the window's page
click 600 500
key 30 97 0
title up KeyA a
key 63 0 0
title the window's page
STEPS

run places "$page" <<'STEPS'
title the window's page
click 600 500
wheel 600 500 -3
title scrolled to 180
wheel 600 500 3
title scrolled to 0
key 107 0 2
title scrolled to 2422
key 102 0 2
title scrolled to 0
key 107 0 0
title scrolled to 2422
key 102 0 0
title scrolled to 0
key 57 32 0
still
whole
size 700 500
title size 700 x 438
still
shot small.png
whole
STEPS

run mouse "file://$page#mouse" <<'STEPS'
title the window's page
move 400 300
title mouse 400 238
click 600 500 2
title twice 2
STEPS

run select "file://$page#select" <<'STEPS'
title the window's page
press 21 431
move 100 431
move 300 431
title selected some words to select
release 300 431
still
shot select.png
whole
click 85 431 2
title selected words
STEPS

run focus "file://$page#focus" <<'STEPS'
title focus
click 600 500
focus 0
title blur
focus 1
title focus
key 38 12 2
title blur
key 1 27 0
title focus
STEPS

# Every page has its own color: what no process paints is white. A click on the second one's ground changes it, so it goes on painting too.
run tabs "$page" <<'STEPS'
title the window's page
color 600 500 eef4ee
click 100 317
title the second page
color 600 500 0a7f3c
click 600 500
color 600 500 7f3c0a
still
shot tabs.png
whole
key 105 0 4
key 15 9 2
title the window's page
color 600 500 eef4ee
key 15 9 3
title the second page
color 600 500 7f3c0a
click 100 97
title the window's page
color 600 500 eef4ee
click 100 277
title the second page
color 600 500 0a7f3c
click 600 500
color 600 500 7f3c0a
key 17 23 2
title the window's page
middle 100 237
still
title the window's page
key 104 0 2
title the second page
color 600 500 0a7f3c
key 17 23 2
title the window's page
click 100 397
title a ]0;b c d
click 100 357
title it did not open
key 20 20 2
title New page
type localhost:9
key 28 13 0
title localhost
still
shot trouble.png
whole
key 38 12 2
type two words
key 28 13 0
still
shot notice.png
whole
STEPS

run history "$page" <<'STEPS'
title the window's page
click 100 237
title the second page
color 600 500 0a7f3c
key 105 0 4
title the window's page
color 600 500 eef4ee
key 106 0 4
title the second page
color 600 500 0a7f3c
click 20 45
title the window's page
click 50 45
title the second page
key 63 0 0
still
title the second page
key 38 12 2
STEPS

run many "$page" < <(echo "title the window's page"; for ((i = 0; i < 99; ++i)); do echo "key 20 20 2"; echo "title New page"; done; echo "tabs 100"; echo "key 20 20 2"; echo "notice 100 pages are open..."; echo "tabs 100"; echo still; echo "shot many.png"; echo whole
    for ((i = 0; i < 99; ++i)); do echo "key 17 23 2"; done; echo "title the window's page"; echo still; echo "shot one.png"; echo whole)

run closes "$page" <<'STEPS'
title the window's page
say pictures shown up to here
key 17 23 2
still
say it goes on
STEPS

# A local page has files read for it, so it has a process of its own: never the one of the website that was there, nor of a local page in another directory.
# What lies below its own directory is its own to read.
elsewhere=$(mktemp -d); mkdir below; echo '<!doctype html><title>the third page</title>' | tee below/third.html > "$elsewhere/third.html"
python3 -u "$here/windowserve.py" "$here" > server.out 2> server.err & server=$!; trap 'kill "$server"; rm -r "$elsewhere"' EXIT
for ((i = 0; i < 100; ++i)); do port=$(sed -nE 's/^port ([0-9]+)$/\1/p' server.out); [ -z "$port" ] || break; sleep .1; done
site=http://localhost:$port/window.html
run between "$site" <<STEPS
title the window's page
process website
key 38 12 2
type $here/second.html
key 28 13 0
title the second page
color 600 500 0a7f3c
other website
process local
key 105 0 4
title the window's page
color 600 500 eef4ee
other local
key 106 0 4
title the second page
color 600 500 0a7f3c
other website
process local
key 38 12 2
type $elsewhere/third.html
key 28 13 0
title the third page
other local
other website
STEPS

# No tab for a file that is not the page's own to read; one for its neighbour.
for asker in "local file://$page" "website $site"; do
    run "opens-${asker%% *}" "${asker#* }#opens=file://$elsewhere/third.html" <<'STEPS'
title the window's page
click 100 517
title it did not open
tabs 1
STEPS
done
run opens-below "file://$page#opens=file://$out/below/third.html" <<'STEPS'
title the window's page
click 100 517
title the third page
tabs 2
STEPS
run opens-neighbour "file://$page#opens=second.html" <<'STEPS'
title the window's page
click 100 517
title the second page
color 600 500 0a7f3c
tabs 2
STEPS

run private --private "$page" <<'STEPS'
title the window's page
click 100 97
type private
title one: private
STEPS

# What the address line says, in each state that a tab can be in, and who gets what the user does then.
evil=http://evil.localhost:$port bank=http://bank.localhost:$port; export BANK_PORT=:$port
at="http://|evil.localhost|:$port/window.html"
run asks "$evil/window.html#keys" <<STEPS
title the window's page
line $at#keys|open|here
click 600 500
key 38 12 2
line editing|$evil/window.html#keys|start
type bank.localhost:$port/never
down 28 13 0
line http://|bank.localhost|:$port/never|none|asked
again 28 13 0
again 28 13 0
up 28 0
key 30 97 0
notice Boosty waits for bank.localhost...
click 600 500
color 600 500 eef4ee
line! http://|bank.localhost|:$port/never|none|asked
key 1 27 0
line $at#keys|open|here
title the window's page
key 30 97 0
title down KeyA a 65
key 38 12 2
type localhost:9/x
key 28 13 0
trouble This page did not load
line http://|localhost|:9/x|none|asked
key 48 98 0
click 600 500
key 105 0 4
trouble
line $at#keys|open|here
color 600 500 eef4ee
still
title down KeyA a 65
STEPS
run asks-empty <<STEPS
title New page
line editing||start
type bank.localhost:$port/never
key 28 13 0
line http://|bank.localhost|:$port/never|none|asked
key 38 12 2
type bank.localhost:$port/second.html
key 28 13 0
title the second page
line http://|bank.localhost|:$port/second.html|open|here
key 38 12 2
type bank.localhost:$port/second.html#x
key 28 13 0
line http://|bank.localhost|:$port/second.html#x|open|here
key 38 12 2
type bank.localhost:$port/gone
key 28 13 0
trouble This page did not load
key 1 27 0
trouble
line http://|bank.localhost|:$port/second.html#x|open|here
STEPS
# A page that never rests: its next step within itself puts an end to what the user has just asked for, before anything comes of it.
run steals "$evil/act?setInterval(()=>{for(const%20end=performance.now()+50;performance.now()<end;);location.hash=Math.random()},1)" <<STEPS
title ready
click 600 300
sleep 500
key 38 12 2
type evil.localhost:$port/second.html
key 28 13 0
title the second page
line http://|evil.localhost|:$port/second.html|open|here
STEPS
# One that loads itself again before the process of the other page has begun; one that does not answer at all.
run restless "$evil/restless" <<STEPS
title restless
key 38 12 2
type bank.localhost:$port/second.html
key 28 13 0
title the second page
line http://|bank.localhost|:$port/second.html|open|here
STEPS
run hangs "$evil/act?while(true);" <<STEPS
title ready
click 600 300
sleep 200
key 38 12 2
type bank.localhost:$port/second.html
key 28 13 0
title the second page
line http://|bank.localhost|:$port/second.html|open|here
STEPS
run silent "$evil/act?while(true);" <<'STEPS'
title ready
click 600 300
process hung
key 30 97 0
notice This page does not answer...
key 19 18 2
sleep 1500
other hung
title ready
loading 0
notice
STEPS
# It answers again before the user has done anything about it.
run answers "$evil/act?for(const end=Date.now()+9000;Date.now()<end;);document.title='awake'" <<'STEPS'
title ready
click 600 300
notice This page does not answer...
title awake
notice
STEPS
# A page of the same site that does not come to its end.
run stops "$evil/window.html" <<STEPS
title the window's page
key 38 12 2
type evil.localhost:$port/stream
key 28 13 0
title stream
sleep 500
loading! 1
key 1 27 0
loading 0
title stream
STEPS
run ends "$evil/window.html" <<'STEPS'
title the window's page
sh kill -9 $PAGE
trouble This page has ended
STEPS
cat >> ends.steps <<STEPS
line $at|none|here
key 19 18 2
trouble
title the window's page
line $at|open|here
losses! 0
STEPS
run ends-pushed "$evil/act?history.pushState('','','/account')" <<STEPS
title ready
click 600 300
line http://|evil.localhost|:$port/account|open|here
sh kill -9 \$PAGE
trouble This page has ended
line http://|evil.localhost|:$port/account|none|here
STEPS
# What the user asked for comes also when the page that was there ends.
run ends-awaited "$evil/window.html" <<STEPS
title the window's page
key 38 12 2
type bank.localhost:$port/late?2500
key 28 13 0
sleep 700
sh kill -9 \$PAGE
title late
line http://|bank.localhost|:$port/late?2500|open|here
trouble
STEPS
# The page that ended is what Ctrl+R brings back, also when the server did not answer the first time, and when another process has been there since.
run ends-away "$evil/again?gone,ends-away" <<STEPS
title again
sh kill -9 \$PAGE
trouble This page has ended
key 19 18 2
trouble This page did not load
line! http://|evil.localhost|:$port/again?gone,ends-away|none|asked
key 19 18 2
title again
trouble
line http://|evil.localhost|:$port/again?gone,ends-away|open|here
STEPS
run hangs-left "$evil/act?while(true);" <<STEPS
title ready
click 600 300
sleep 200
process hung
key 38 12 2
type bank.localhost:$port/never
key 28 13 0
sleep 7000
other hung
line! http://|bank.localhost|:$port/never|none|asked
key 1 27 0
trouble This page has ended
line http://|evil.localhost|:$port/act?while(true);|none|here
key 19 18 2
title ready
trouble
loading 0
line http://|evil.localhost|:$port/act?while(true);|open|here
losses! 0
STEPS
# The page that is there is asked first whether another one may come. One that hangs keeps the user's "no more" from nobody.
run hangs-escape "$evil/act?while(true);" <<STEPS
title ready
click 600 300
sleep 200
key 38 12 2
type bank.localhost:$port/second.html
key 28 13 0
line http://|bank.localhost|:$port/second.html|none|asked
key 1 27 0
line http://|evil.localhost|:$port/act?while(true);|open|here
loading 0
STEPS
# It hangs after it was asked: at the end of the page, and while the server takes its time.
run hangs-later "$evil/act?onpagehide=()=>{while(true);}" <<STEPS
title ready
click 600 300
key 38 12 2
type evil.localhost:$port/second.html
key 28 13 0
title the second page
line http://|evil.localhost|:$port/second.html|open|here
STEPS
run hangs-waiting "$evil/act?setTimeout(()=>{while(true);},1000)" <<STEPS
title ready
click 600 300
key 38 12 2
type evil.localhost:$port/late?2500
key 28 13 0
title late
line http://|evil.localhost|:$port/late?2500|open|here
STEPS
# A process that needs long to begin is no page that does not answer: it is held right after its birth, for longer than a page may be silent.
run slow <<STEPS
title New page
sh pages() { pgrep -P \$BROWSER -f '^WebKitWebProcess '; }; known=" \$(pages | tr '\\n' ' ')"; (for i in \$(seq 3000); do for p in \$(pages); do case "\$known" in *" \$p "*) ;; *) kill -STOP \$p; echo \$p > slow.pid; sleep 6; kill -CONT \$p; exit;; esac; done; done) > /dev/null 2>&1 &
type bank.localhost:$port/second.html
key 28 13 0
sleep 4500
sh [ -s slow.pid ]
line! http://|bank.localhost|:$port/second.html|none|asked
title the second page
line http://|bank.localhost|:$port/second.html|open|here
sh [ "\$PAGE" = "\$(cat slow.pid)" ]
STEPS
# Two tabs with one process, and the user of one ends it.
run ends-two "$evil/act?window.open('/second.html');setTimeout(()=>{while(true);},1000)" <<STEPS
title ready
click 600 300
title the second page
sleep 1300
key 15 9 3
title ready
key 38 12 2
type bank.localhost:$port/window.html
key 28 13 0
title the window's page
trouble
key 15 9 2
trouble This page has ended
STEPS
run ends-early "$page" <<STEPS
title the window's page
key 38 12 2
type bank.localhost:$port/never
key 28 13 0
line http://|bank.localhost|:$port/never|none|asked
sleep 1500
sh n=0; for p in \$(pgrep -P \$BROWSER -f '^WebKitWebProcess '); do [ \$p = \$PAGE ] || { kill -9 \$p && n=1; }; done; [ \$n = 1 ]
trouble This page did not load
because The process that was to show it came to an end.
line! http://|bank.localhost|:$port/never|none|asked
key 105 0 4
trouble
title the window's page
STEPS
# Back, forward and loading again are asked for as an address is: they come, or the user ends them.
others="for p in \$(pgrep -P \$BROWSER -f '^WebKitWebProcess '); do [ \$p = \$PAGE ] || kill -9 \$p; done"
run back-ends "$evil/again?never,back-ends" <<STEPS
title again
key 38 12 2
type bank.localhost:$port/window.html#keys
key 28 13 0
title the window's page
sleep 500
# The page that was kept has to come from its server.
sh $others
sleep 300
key 105 0 4
line http://|evil.localhost|:$port/again?never,back-ends|none|asked
sleep 700
loading! 1
key 1 27 0
line http://|bank.localhost|:$port/window.html#keys|open|here
loading 0
key 1 27 0
title down Escape Escape 27
STEPS
# Behind a way back that led nowhere lies the page that is there, and the window stands at it: the way back leads there once more, and there is no way forward.
run back-not "$evil/again?gone,back-not" <<STEPS
title again
key 38 12 2
type bank.localhost:$port/window.html#keys
key 28 13 0
title the window's page
sleep 500
sh $others
sleep 300
key 105 0 4
trouble This page did not load
key 105 0 4
trouble
line http://|bank.localhost|:$port/window.html#keys|open|here
key 106 0 4
sleep 300
line http://|bank.localhost|:$port/window.html#keys|open|here
key 105 0 4
title again
line http://|evil.localhost|:$port/again?gone,back-not|open|here
key 106 0 4
title the window's page
STEPS
# A page that ends while its user is on the way back from it is the one that comes when they load again, not the one that they gave up.
run back-ended "$evil/again?never,back-ended" <<STEPS
title again
key 38 12 2
type bank.localhost:$port/window.html#keys
key 28 13 0
title the window's page
sleep 500
sh $others
sleep 300
key 105 0 4
line http://|evil.localhost|:$port/again?never,back-ended|none|asked
sleep 300
sh kill -9 \$PAGE
sleep 700
key 1 27 0
trouble This page has ended
key 19 18 2
title the window's page
trouble
line http://|bank.localhost|:$port/window.html#keys|open|here
STEPS
run back-restless "$bank/second.html" <<STEPS
title the second page
key 38 12 2
type evil.localhost:$port/restless
key 28 13 0
title restless
sleep 500
key 105 0 4
title the second page
line http://|bank.localhost|:$port/second.html|open|here
sleep 700
title the second page
STEPS
# A page that asks for a load without a pause makes the engine forget, for certain, that it was to go back.
run back-busy "$bank/second.html" <<STEPS
title the second page
key 38 12 2
type evil.localhost:$port/busy
key 28 13 0
title busy
sleep 500
key 105 0 4
title the second page
line http://|bank.localhost|:$port/second.html|open|here
sleep 300
title the second page
STEPS
run busy-away "$evil/busy" <<STEPS
title busy
key 38 12 2
type bank.localhost:$port/second.html
key 28 13 0
title the second page
line http://|bank.localhost|:$port/second.html|open|here
STEPS
# The engine has one place for a load that needs another process, and a page that goes to another site takes it. One that does so without a pause ends the user's
# load for certain, again and again, until its own process is gone.
run roams-back "$bank/late?900" <<STEPS
title late
key 38 12 2
type evil.localhost:$port/roams
key 28 13 0
title roams
sleep 500
sh $others
sleep 300
key 105 0 4
title late
line http://|bank.localhost|:$port/late?900|open|here
losses! 4
STEPS
run roams-late "$evil/roams" <<STEPS
title roams
key 38 12 2
type bank.localhost:$port/late?900
key 28 13 0
title late
line http://|bank.localhost|:$port/late?900|open|here
losses! 4
STEPS
# A place in the same page, whose address the page changes while it goes there.
run back-moves "$evil/act?history.pushState(1,'','/a');onpopstate=()=>{history.replaceState(3,'','/c');document.title='popped'}" <<STEPS
title ready
click 600 300
line http://|evil.localhost|:$port/a|open|here
key 105 0 4
title popped
line http://|evil.localhost|:$port/c|open|here
loading 0
key 106 0 4
line http://|evil.localhost|:$port/c|open|here
loading 0
STEPS
# A page that goes on within its own site takes the place too.
run homes "$evil/homes" <<STEPS
title homes
key 38 12 2
type bank.localhost:$port/late?900
key 28 13 0
title late
line http://|bank.localhost|:$port/late?900|open|here
losses! 4
STEPS
# The page went back, and went on from there at once: it did what its user asked for, and keeps what they typed.
run back-pushes "$evil/does?pushes" <<STEPS
title ready
sh echo \$PAGE > pushes.pid
click 600 300
title went
key 105 0 4
title popped
line http://|evil.localhost|:$port/c|open|here
sleep 500
line! http://|evil.localhost|:$port/c|open|here
losses! 0
loading 0
sh [ "\$PAGE" = "\$(cat pushes.pid)" ]
STEPS
# A link has begun a load at another site when its user goes back within the page: what they did last counts.
run back-slow "$evil/does?slow" <<STEPS
title ready
click 600 300
title went
click 600 300
loading 1
sleep 300
key 105 0 4
title popped
line http://|evil.localhost|:$port/does?slow|open|here
loading 0
losses! 0
STEPS
# The user's way back to the answer of a form ends when they do not want to send it again, and costs the page that is there nothing.
run back-form "$evil/form" <<STEPS
title form
click 600 300
title answer
key 38 12 2
type evil.localhost:$port/page?one,0
key 28 13 0
title one
key 38 12 2
type evil.localhost:$port/page?two,0
key 28 13 0
title two
key 38 12 2
type evil.localhost:$port/page?three,0
key 28 13 0
title three
key 38 12 2
type evil.localhost:$port/page?four,0
key 28 13 0
title four
key 105 0 4
title three
key 105 0 4
title two
key 105 0 4
title one
sh echo \$PAGE > stays.pid
key 105 0 4
asks This page was the answer to a form...
sleep 600
key 1 27 0
asks
line http://|evil.localhost|:$port/page?one,0|open|here
trouble
loading 0
sleep 700
asks
losses! 0
sh [ "\$PAGE" = "\$(cat stays.pid)" ]
title one
STEPS
run back-form-far "$evil/form" <<STEPS
title form
click 600 300
title answer
key 38 12 2
type bank.localhost:$port/second.html
key 28 13 0
title the second page
sleep 500
sh $others
sleep 300
key 105 0 4
asks This page was the answer to a form...
sleep 600
key 1 27 0
asks
line http://|bank.localhost|:$port/second.html|open|here
trouble
loading 0
sleep 700
asks
losses! 0
title the second page
# The process that asked in vain has gone.
sh [ "\$(pgrep -P \$BROWSER -f '^WebKitWebProcess ')" = "\$PAGE" ]
STEPS
# The page has the user's way back before it, and behind that the user's end of it.
run back-escape "$bank/second.html" <<STEPS
title the second page
key 38 12 2
type evil.localhost:$port/does?sleeps
key 28 13 0
title ready
click 600 300
sleep 200
key 105 0 4
sleep 200
key 1 27 0
title awake
sleep 1000
title awake
line http://|evil.localhost|:$port/does?sleeps|open|here
loading 0
STEPS
# Who takes a step back has never left: the page that is there stays as it is.
run back-forth "$bank/late?2500" <<STEPS
title late
key 38 12 2
type evil.localhost:$port/does?sleeps
key 28 13 0
title ready
click 600 300
title awake
sh echo \$PAGE > forth.pid
sleep 500
sh $others
sleep 300
key 105 0 4
line http://|bank.localhost|:$port/late?2500|none|asked
key 106 0 4
title awake
line http://|evil.localhost|:$port/does?sleeps|open|here
loading 0
sleep 3000
title awake
line http://|evil.localhost|:$port/does?sleeps|open|here
loading 0
sh [ "\$PAGE" = "\$(cat forth.pid)" ]
STEPS
# Two steps are two, also while the page is too busy for the first.
run back-twice "$evil/second.html" <<STEPS
title the second page
key 38 12 2
type evil.localhost:$port/does?twice
key 28 13 0
title ready
click 600 300
title went
click 600 300
sleep 200
key 105 0 4
key 105 0 4
title the second page
line http://|evil.localhost|:$port/second.html|open|here
loading 0
STEPS
# Within one document the page is on its way before its user takes the step back, and has to be told.
run back-forth-in "$evil/does?twice" <<STEPS
title ready
click 600 300
title went
click 600 300
sleep 200
key 105 0 4
key 106 0 4
title popped 1
line http://|evil.localhost|:$port/a|open|here
loading 0
sleep 500
title popped 1
STEPS
# A page that is busy for a while has not refused what its user asked for.
run back-busy-long "$evil/second.html" <<STEPS
title the second page
key 38 12 2
type evil.localhost:$port/does?long
key 28 13 0
title ready
click 600 300
sleep 200
key 105 0 4
title the second page
losses! 0
loading 0
STEPS
# A link is on its way to another site when its user goes to a place in the page.
run part-slow "$evil/does?slow" <<STEPS
title ready
click 600 300
title went
click 600 300
sleep 300
key 38 12 2
type evil.localhost:$port/a#part
key 28 13 0
line http://|evil.localhost|:$port/a#part|open|here
loading 0
title popped
STEPS
# What Boosty itself does not take has not ended itself.
run refuses-far "$evil/second.html" <<STEPS
title the second page
key 38 12 2
type bank.localhost:$port/zip
key 28 13 0
asks bank.localhost gives you a file...
sleep 600
key 1 27 0
asks
trouble
line http://|evil.localhost|:$port/second.html|open|here
loading 0
STEPS
# A page's process that somebody has taken over says anything about the load that it is given, or nothing.
run leaves "$evil/second.html" <<STEPS
title the second page
key 38 12 2
type bank.localhost:$port/page?there,0
key 28 13 0
title there
line http://|bank.localhost|:$port/page?there,0|open|here
STEPS
# The page goes on while its user is on the way forward, and the history has that place no more. Its address is still what they want to see.
run forward-gone "$evil/does?hash" <<STEPS
title ready
key 38 12 2
type evil.localhost:$port/late?900
key 28 13 0
title late
key 38 12 2
type bank.localhost:$port/window.html#keys
key 28 13 0
title the window's page
sleep 500
# Neither page is kept any more, so the way forward has to be loaded, and the page that is there can end that.
sh $others
sleep 300
key 105 0 4
key 105 0 4
title ready
click 600 300
key 106 0 4
title late
line http://|evil.localhost|:$port/late?900|open|here
key 105 0 4
line http://|evil.localhost|:$port/does?hash#x|open|here
STEPS
# The way forward leads to a page whose server hangs up, and meanwhile the page that is there goes on: the history has that place no more. Who asks once more gets its address.
run forward-lost "$evil/does?hash" <<STEPS
title ready
key 38 12 2
type bank.localhost:$port/again?gone,forward-lost
key 28 13 0
title again
sleep 500
key 105 0 4
title ready
sh $others
sleep 300
click 600 300
key 106 0 4
trouble This page did not load
sleep 700
key 19 18 2
title again
line http://|bank.localhost|:$port/again?gone,forward-lost|open|here
STEPS
# Its address may be one that a page had chosen, and the browser does not know any more. It does not say that its user has typed it.
run forward-told "$evil/does?hash" <<STEPS
title ready
key 38 12 2
type bank.localhost:$port/told?gone
key 28 13 0
title told: none
sleep 500
key 105 0 4
title ready
sh $others
sleep 300
click 600 300
key 106 0 4
trouble This page did not load
sleep 700
key 19 18 2
title told: cross-site
STEPS
# All local pages have one origin: one of another directory hears nothing of this one and holds none of its locks. Two pages of one website do.
mkdir talk-one talk-two; curl -s "$evil/talks" | tee talk-one/talks.html > talk-two/talks.html
for asker in "local file://$out/talk-one/talks.html file://$out/talk-two/talks.html nothing nothing" "website $evil/talks $evil/talks locked from evil.localhost"; do
    read -r kind first second is hears <<< "$asker"; me=talk-one other=talk-two; [ "$kind" = local ] || me=evil.localhost other=evil.localhost
    run "talks-$kind" "$first" <<STEPS
title talks $me: nothing
key 20 20 2
type $second
key 28 13 0
title talks $other: $is
click 600 300
sleep 700
key 2 49 2
title talks $me: $hears
sleep 300
title talks $me: $hears
STEPS
done
# The link to a page that was visited has another colour: between local pages, and between websites. A website's link to a local page never says that it was opened.
mkdir marks; curl -s "$evil/marks?file://$out/marks/b.html" > marks/marks.html; echo '<!doctype html><title>the marked page</title>' > marks/b.html
# Each tab has a table of its own, so the website stands in the tab where that page was.
run marks "file://$out/marks/marks.html" "$evil/marks?$evil/second.html" <<STEPS
key 2 49 2
title marks here b.html
color 600 500 3b5fa0
click 600 400
title the marked page
key 105 0 4
title marks here b.html
color 600 500 7f3c0a
key 38 12 2
type $evil/marks?file://$out/marks/b.html
key 28 13 0
title marks evil.localhost b.html
color 600 500 3b5fa0
sleep 500
color 600 500 3b5fa0
key 3 50 2
title marks evil.localhost second.html
color 600 500 3b5fa0
click 600 400
title the second page
key 105 0 4
title marks evil.localhost second.html
color 600 500 7f3c0a
STEPS
# The tab that a page has opened has no address of its own when nothing came.
run reload-nothing "$evil/act?window.open('http://localhost:9/')" <<STEPS
title ready
click 600 300
tabs 2
sleep 500
key 19 18 2
notice There is nothing here that could be loaded again.
loading 0
STEPS
# When its process is gone too, nothing says that it could be loaded, and no process is begun for it.
run ended-nothing "$evil/act?window.open('')" <<STEPS
title ready
click 600 300
tabs 2
sleep 500
sh kill -9 \$PAGE
trouble This page has ended
because Its process came to an end. The other pages are not touched by that.
key 19 18 2
notice There is nothing here that could be loaded again.
trouble This page has ended
sleep 300
sh [ -z "\$(pgrep -P \$BROWSER -f '^WebKitWebProcess ')" ]
STEPS
# A page that did not come once more is still there, and is seen while its user tries again.
run reload-twice "$evil/thrice?seen" <<STEPS
title once
click 600 300
title clicked
key 19 18 2
trouble This page did not load
key 19 18 2
trouble
sleep 500
click 600 300
loading! 1
key 1 27 0
loading 0
title clicked again
STEPS
# The page that is there hangs when the user's load has a process of its own already, and that needs nothing from it.
run hangs-far "$evil/act?setTimeout(()=>{while(true);},700)" <<STEPS
title ready
click 600 300
key 38 12 2
type bank.localhost:$port/late?6500
key 28 13 0
title late
line http://|bank.localhost|:$port/late?6500|open|here
losses! 0
STEPS
# A page with next to nothing on it is shown, and takes clicks, while its picture is still awaited.
run shows-stuck "$evil/field?one,stuck" <<STEPS
title one new at 0 says -
color 600 500 eef4ee
click 100 77
type abc
title one new at 0 says abc
loading! 1
STEPS
# It waits for a style sheet, and not longer than that: this one comes after three seconds and changes nothing.
run shows-sheet "$evil/field?one,sheet" <<STEPS
title one new at 0 says -
color! 600 500 0b0d0e
color 600 500 eef4ee
click 100 77
type abc
title one new at 0 says abc
loading! 1
STEPS
# What was typed into a page and how far it was scrolled come back with it, whether the page itself was kept or has to be loaded anew: the engine keeps two for Back,
# and one that was kept is gone when others of its site took its place or when its process has ended.
run words-kept "$evil/field?one" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 38 12 2
type $evil/second.html
key 28 13 0
title the second page
still
key 105 0 4
title one kept at 180 says abc
STEPS
run words-dropped "$evil/field?one" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 38 12 2
type $evil/field?two
key 28 13 0
title two new at 0 says -
still
key 38 12 2
type $evil/field?three
key 28 13 0
title three new at 0 says -
still
key 38 12 2
type $evil/field?four
key 28 13 0
title four new at 0 says -
still
key 105 0 4
title three kept at 0 says -
still
key 105 0 4
title two kept at 0 says -
still
key 105 0 4
title one again at 180 says abc
STEPS
run words-ended "$evil/field?one" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 38 12 2
type $evil/second.html
key 28 13 0
title the second page
still
sh kill -9 \$PAGE
trouble This page has ended
key 105 0 4
title one again at 180 says abc
STEPS
run words-far "$evil/field?one" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 38 12 2
type $bank/second.html
key 28 13 0
title the second page
still
sh n=0; for p in \$(pgrep -P \$BROWSER -f '^WebKitWebProcess '); do [ \$p = \$PAGE ] || { kill -9 \$p && n=1; }; done; [ \$n = 1 ]
sleep 500
key 105 0 4
title one again at 180 says abc
STEPS
run words-ahead "$evil/second.html" <<STEPS
title the second page
key 38 12 2
type $evil/field?one
key 28 13 0
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 105 0 4
title the second page
still
sh kill -9 \$PAGE
trouble This page has ended
key 106 0 4
title one again at 180 says abc
STEPS
# What counts is what stood there when its user left, not what the page made of it on the way out. The page that was kept shows that it did.
run words-swap "$evil/field?one,swap" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 38 12 2
type $evil/second.html
key 28 13 0
title the second page
still
sh kill -9 \$PAGE
trouble This page has ended
key 105 0 4
title one again at 180 says abc
STEPS
run words-swap-kept "$evil/field?one,swap" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 38 12 2
type $evil/second.html
key 28 13 0
title the second page
still
key 105 0 4
title one kept at 180 says -
STEPS
run words-hide "$evil/field?one,hide" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 38 12 2
type $evil/second.html
key 28 13 0
title the second page
still
sh kill -9 \$PAGE
trouble This page has ended
key 105 0 4
title one again at 180 says abc
STEPS
run words-hide-kept "$evil/field?one,hide" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 38 12 2
type $evil/second.html
key 28 13 0
title the second page
still
key 105 0 4
title one kept at 180 says -
STEPS
# The same of a page that cannot be kept, for the next one clears the cache: the engine would save it a second time.
run words-cleared "$evil/field?one,swap" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 38 12 2
type $evil/clears
key 28 13 0
title cleared
still
key 105 0 4
title one again at 180 says abc
STEPS
# What a page does not want remembered is not.
run words-off "$evil/field?one,off" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 38 12 2
type $evil/second.html
key 28 13 0
title the second page
still
sh kill -9 \$PAGE
trouble This page has ended
key 105 0 4
title one again at 180 says -
STEPS
run words-password "$evil/field?one,password" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
key 38 12 2
type $evil/second.html
key 28 13 0
title the second page
still
sh kill -9 \$PAGE
trouble This page has ended
key 105 0 4
title one again at 180 says -
STEPS
# A page that goes on by itself.
run words-goes "$evil/field?one,goes" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
still
click 600 300
title the second page
still
sh kill -9 \$PAGE
trouble This page has ended
key 105 0 4
title one again at 180 says abc
STEPS
# A page that is still loading when its user leaves: one of its pictures never comes.
run words-early "$evil/field?one,slow" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
loading! 1
key 38 12 2
type $evil/second.html
key 28 13 0
title the second page
still
sh kill -9 \$PAGE
trouble This page has ended
key 105 0 4
title one again at 180 says abc
STEPS
run words-early-far "$evil/field?one,slow" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
loading! 1
key 38 12 2
type $bank/second.html
key 28 13 0
title the second page
still
sh n=0; for p in \$(pgrep -P \$BROWSER -f '^WebKitWebProcess '); do [ \$p = \$PAGE ] || { kill -9 \$p && n=1; }; done; [ \$n = 1 ]
sleep 500
key 105 0 4
title one again at 180 says abc
STEPS
run words-early-swap "$evil/field?one,slowswap" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
wheel 600 500 -3
title one new at 180 says abc
loading! 1
key 38 12 2
type $evil/second.html
key 28 13 0
title the second page
still
sh kill -9 \$PAGE
trouble This page has ended
key 105 0 4
title one again at 180 says abc
STEPS
# Two visits to one address, the later one still loading when it is entered once more: what was typed there does not go to the visit before.
run words-twice "$evil/field?one,sends" <<STEPS
title one new at 0 says -
click 100 77
type abc
title one new at 0 says abc
still
click 600 500
title sent again at 0 says -
click 100 77
type xyz
title sent again at 0 says xyz
loading! 1
key 38 12 2
key 28 13 0
title one again at 0 says -
still
sh kill -9 \$PAGE
trouble This page has ended
key 105 0 4
title one again at 0 says abc
STEPS
# The same for a frame.
run words-frame "$evil/around?one" <<STEPS
title around one new at 0 says -
click 100 77
type abc
title around one new at 0 says abc
wheel 600 500 -3
title around one new at 180 says abc
still
key 38 12 2
type $evil/second.html
key 28 13 0
title the second page
still
sh kill -9 \$PAGE
trouble This page has ended
key 105 0 4
title around one again at 180 says abc
STEPS
run words-frame-far "$evil/around?one" <<STEPS
title around one new at 0 says -
click 100 77
type abc
title around one new at 0 says abc
wheel 600 500 -3
title around one new at 180 says abc
still
key 38 12 2
type $bank/second.html
key 28 13 0
title the second page
still
sh n=0; for p in \$(pgrep -P \$BROWSER -f '^WebKitWebProcess '); do [ \$p = \$PAGE ] || { kill -9 \$p && n=1; }; done; [ \$n = 1 ]
sleep 500
key 105 0 4
title around one again at 180 says abc
STEPS
# The history of a frame.
run back-frame "$bank/framed?bank.localhost:$port/frame?1" <<STEPS
title frame 1
still
click 600 300
title frame 2
key 105 0 4
title frame 1
line http://|bank.localhost|:$port/framed?bank.localhost:$port/frame?1|open|here
loading 0
key 106 0 4
title frame 2
loading 0
click 600 300
title frame 3
STEPS
# Who goes on in a page while it is loaded once more wants what they have clicked.
run reload-click "$evil/again?never,reload-click" <<STEPS
title again
still
key 19 18 2
sleep 700
loading! 1
line! http://|evil.localhost|:$port/again?never,reload-click|open|here
click 600 300
title the second page
sleep 1200
title the second page
line http://|evil.localhost|:$port/second.html|open|here
loading 0
STEPS
# A site that ends its load by itself: the page that is there has nothing to do with that and keeps its process.
run moved-away "$evil/window.html#keys" <<STEPS
title the window's page
process here
sh echo \$PAGE > moved.pid
key 38 12 2
type bank.localhost:$port/to?blob:x
key 28 13 0
trouble This page did not load
because The website ended the load by itself.
line! http://|bank.localhost|:$port/to?blob:x|none|asked
key 1 27 0
trouble
line http://|evil.localhost|:$port/window.html#keys|open|here
sh [ "\$PAGE" = "\$(cat moved.pid)" ]
still
key 30 97 0
title down KeyA a 65
STEPS
run covers "$evil/window.html" <<STEPS
title the window's page
color 600 500 eef4ee
key 38 12 2
type bank.localhost:$port/half?4
key 28 13 0
line http://|bank.localhost|:$port/half?4|open|here
click! 600 500
color 600 500 0b0d0e
color 600 500 123456
title half
STEPS
# What the page before leaves of its picture goes at once when a part of it is painted over.
run uncovers "$evil/window.html" <<STEPS
title the window's page
color 600 500 eef4ee
key 38 12 2
type bank.localhost:$port/half?4,1500
key 28 13 0
key 30 97 0
notice Boosty waits for bank.localhost...
color! 600 500 eef4ee
together 700 75 600 500
line http://|bank.localhost|:$port/half?4,1500|open|here
color! 600 500 0b0d0e
click! 600 500
color 600 500 123456
title half
STEPS
run waits "$evil/window.html" <<STEPS
title the window's page
key 38 12 2
type bank.localhost:$port/late?1500
key 28 13 0
key 30 97 0
notice Boosty waits for bank.localhost...
title late
notice
color 600 500 123456
STEPS
# The page that is there ends the load once, and it is begun again: the user still waits for the same.
run waits-on "$evil/act?setTimeout(()=>location.hash='x',1200)" <<STEPS
title ready
click 600 300
key 38 12 2
type evil.localhost:$port/late?4000
key 28 13 0
key 30 97 0
notice Boosty waits for evil.localhost...
sleep 1500
notice! Boosty waits for evil.localhost...
sleep 1800
losses! 1
title late
notice
STEPS
run trouble-stays "$evil/act?setTimeout(()=>location.reload(),2500)" <<STEPS
title ready
click 600 300
key 38 12 2
type localhost:9/x
key 28 13 0
trouble This page did not load
sleep 3500
line! http://|localhost|:9/x|none|asked
trouble This page did not load
key 1 27 0
trouble
title ready
STEPS
run blank-taken "$evil/act?w=window.open('$bank/second.html');setTimeout(()=>{w.location='about:blank';setTimeout(()=>{w.document.title='Halcyon:sign-in'},700)},1500)" <<STEPS
title ready
click 600 300
title the second page
title Halcyon:sign-in
line |about:blank|  made by http://evil.localhost|none|here
STEPS
run blank-frame "$bank/framed?evil.localhost:$port/act?w=window.open('');w.document.title='sign-in'" <<STEPS
title news
still
click 600 300
title sign-in
line |about:blank|  made by another page|none|here
still
line! |about:blank|  made by another page|none|here
STEPS
# The same before a page has come, and that may be never.
run blank-frame-waits "$bank/framed?evil.localhost:$port/act?w=window.open('/never');w.document.title='sign-in'" <<STEPS
title news
still
click 600 300
title sign-in
line |about:blank|  made by another page|none|here
STEPS
# A local page is named only where the browser gave its process a local page's place.
echo '<!doctype html><title>ready</title><script>onclick = () => { w = window.open(""); w.document.title = "sign-in" }</script>' > blank-local.html
run blank-local "$PWD/blank-local.html" <<STEPS
title ready
click 600 300
title sign-in
line |about:blank|  made by a local page|none|here
STEPS
# One whose address never comes, and until then whoever opened it writes in it.
run blank-waits "$evil/act?w=window.open('/never');w.document.title='sign-in'" <<STEPS
title ready
click 600 300
title sign-in
line |about:blank|  made by http://evil.localhost|none|here
STEPS
run blank "$evil/act?w=window.open('');w.document.title='Halcyon:sign-in'" <<STEPS
title ready
click 600 300
title Halcyon:sign-in
line |about:blank|  made by http://evil.localhost|none|here
STEPS
# The page of the user's own tab goes to an empty one: the tab was opened by nobody, and yet somebody is behind this page.
run blank-goes "$evil/act?location='about:blank'" <<STEPS
title ready
click 600 300
title about:blank
line |about:blank|  made by another page|none|here
key 38 12 2
type bank.localhost:$port/second.html
key 28 13 0
title the second page
line http://|bank.localhost|:$port/second.html|open|here
key 105 0 4
title about:blank
line |about:blank|  made by another page|none|here
STEPS
# And one that the user has asked for is nobody's, although a page had opened the tab.
run blank-asked "$evil/act?window.open('$bank/second.html','_blank','noopener')" <<STEPS
title ready
click 600 300
title the second page
tabs 2
key 38 12 2
type about:blank
key 28 13 0
title about:blank
line |about:blank||none|here
STEPS
# Nor does somebody get behind it when it is loaded once more, or when its user comes back to it.
run blank-again "$bank/second.html" <<STEPS
title the second page
key 38 12 2
type about:blank
key 28 13 0
title about:blank
line |about:blank||none|here
key 19 18 2
sleep 1000
loading 0
line |about:blank||none|here
key 38 12 2
type evil.localhost:$port/second.html
key 28 13 0
title the second page
line http://|evil.localhost|:$port/second.html|open|here
key 105 0 4
title about:blank
line |about:blank||none|here
STEPS
# In another process the tab is out of the hands of the page that opened it, and an empty page there is nobody's too. The engine hears of it from the page that is closed, a moment later.
run blank-asked-far "$evil/act?w=window.open('$evil/second.html')" <<STEPS
title ready
click 600 300
title the second page
tabs 2
key 38 12 2
type bank.localhost:$port/second.html
key 28 13 0
line http://|bank.localhost|:$port/second.html|open|here
sleep 1000
key 38 12 2
type about:blank
key 28 13 0
title about:blank
line |about:blank||none|here
STEPS
# The page that opened it can write there, and it has no name to be shown by: its server has put it into a box.
run blank-asked-box "$evil/boxed?w=window.open('/second.html')" <<STEPS
title ready
click 600 300
title the second page
tabs 2
key 38 12 2
type about:blank
key 28 13 0
title about:blank
line |about:blank|  made by another page|none|here
STEPS
# And one that has a name is named.
run blank-asked-held "$evil/act?w=window.open('$evil/second.html')" <<STEPS
title ready
click 600 300
title the second page
tabs 2
key 38 12 2
type about:blank
key 28 13 0
title about:blank
line |about:blank|  made by http://evil.localhost|none|here
STEPS
long=$(printf 'a%.0s' {1..400})/https://www.bank.example/login
run edits "http://user:secret@evil.localhost:$port/window.html?$long" <<STEPS
title the window's page
line $at?$long|open|here
key 38 12 2
line editing|$evil/window.html?$long|start
key 42 0 1
line! editing|$evil/window.html?$long|start
key 107 0 0
line editing|$evil/window.html?$long|cut
still
shot edits.png
key 1 27 0
line $at?$long|open|here
STEPS

# A page does nothing to the line that the user is writing in, and no key of theirs gets to it.
run writes-behind "$evil/act?window.open('/closes?3000')" <<'STEPS'
title ready
click 600 300
title closes
tabs 2
key 2 49 2
title ready
key 38 12 2
type half an addr
sleep 4000
tabs 1
line! editing|half an addr|start
STEPS
run writes-here "$evil/act?window.open('/closes?3000')" <<'STEPS'
title ready
click 600 300
title closes
key 38 12 2
type half an addr
sleep 4000
tabs 2
line! editing|half an addr|start
title New page
STEPS
run writes-opens "$evil/act?setTimeout(\"window.open('/closes?99999')\",700)" <<'STEPS'
title ready
click 600 300
key 38 12 2
type half an addr
sleep 2000
tabs 2
line! editing|half an addr|start
title ready
STEPS
run opens-one "$evil/act?for(i=0;i<9;i++)window.open('/closes?99999')" <<'STEPS'
title ready
click 600 300
title closes
still
tabs 2
STEPS

# What the user does in one page is no leave for the next one, and what they press there is not let go of here.
run opens-next "$evil/act?location='/page?next,document.title=window.open(%22/second.html%22)?%22it opened%22:%22it did not open%22'" <<'STEPS'
title ready
click 600 300
title it did not open
tabs 1
STEPS
run released "$evil/page?presses,onmousedown=()=>location='/page?releases,onmouseup=()=>document.title=%22released%22'" <<'STEPS'
title presses
still
press 600 300
title releases
still
release 600 300
sleep 500
title releases
click 600 300
title released
STEPS
run closes-asked "$evil/act?window.open('/closes?3000')" <<STEPS
title ready
click 600 300
title closes
key 38 12 2
type bank.localhost:$port/never
key 28 13 0
sleep 4000
tabs 2
line! http://|bank.localhost|:$port/never|none|asked
STEPS
run closes-back "$evil/act?window.open('/closes?2500')" <<'STEPS'
title ready
key 20 20 2
title New page
key 2 49 2
title ready
click 600 300
title closes
tabs 3
title ready
tabs 2
STEPS
run closes-last "$evil/closes?500" <<'STEPS'
title closes
title New page
tabs 1
line editing||start
STEPS
run behind-most "$evil/links" < <(echo "title links"; for ((i = 0; i < 79; ++i)); do echo "key 20 20 2"; echo "title New page"; done; printf '%s\n' "key 2 49 2" "title links" "middle 100 117" "notice So many pages are open..." "tabs 80")

# More tabs than the line can show: it moves, by the signs at its ends, by the wheel, and to the tab that comes to the front.
run strip "$evil/find?q=0" < <(echo "title found: 0"; for ((i = 1; i < 15; ++i)); do printf '%s\n' "key 20 20 2" "type evil.localhost:$port/find?q=$i" "key 28 13 0" "title found: $i"; done
    printf '%s\n' still "shot strip.png" "click 868 10" "title found: 14" "click 10 10" "click 122 10" "title found: 1" "wheel 300 10 -3" "click 868 10" "title found: 14" "key 2 49 2" "title found: 0" "click 50 10" "title found: 0" whole)

# More pages than processes. The one that was not seen for the longest time is put aside, and comes back as it was; one that the user has written into stays.
others() { # FROM TO [STEP...]: a page each of a site of its own, and what is done there
    local i s; for ((i = $1; i <= $2; ++i)); do printf '%s\n' "key 20 20 2" "type site$i.localhost:$port/sleeper?$i" "key 28 13 0" "title $i at 0 says -"; for s in "${@:3}"; do echo "${s//%/$i}"; done; done
}
run sleeps "$evil/sleeper?0" < <(printf '%s\n' "title 0 at 0 says -" "click 100 77" "type words" "title 0 at 0 says words" "process written"
    others 1 1 "wheel 500 300 -5" "title % at 300 says -" "process scrolled"; others 2 24
    printf '%s\n' "asleep 1" "key 2 49 2" "title 0 at 0 says words" "same written" "key 3 50 2" "line http://|site1.localhost|:$port/sleeper?1|open|here" "title 1 at 300 says -" "other scrolled" "process back" "asleep 1"
    printf '%s\n' "key 4 51 2" "line http://|site2.localhost|:$port/sleeper?2|open|here" "title 2 at 0 says -" "asleep 1" "key 3 50 2" "title 1 at 300 says -" "same back" "asleep 1" "tabs 25")
# Memory runs short long before there are too many pages: one tab after the other goes, until it is enough, and never the one in front.
run sleeps-short "$evil/sleeper?0" < <(printf '%s\n' "title 0 at 0 says -" "process p0"; others 1 3 "process p%"
    printf '%s\n' "short 2" "asleep 2" "sleep 2500" "asleep 2" "same p3" "key 4 51 2" "line http://|site2.localhost|:$port/sleeper?2|open|here" "title 2 at 0 says -" "same p2"
    printf '%s\n' "key 2 49 2" "line http://|evil.localhost|:$port/sleeper?0|open|here" "title 0 at 0 says -" "other p0" "asleep 1" "process back" "short 50" "asleep 3" "sleep 1500" "same back" "tabs 4")
run sleeps-written "$evil/sleeper?0" < <(printf '%s\n' "title 0 at 0 says -" "click 100 77" "type w0" "title 0 at 0 says w0" "process first"
    others 1 24 "click 100 77" "type w%" "title % at 0 says w%"; printf '%s\n' "sleep 2000" "asleep 0" "key 2 49 2" "title 0 at 0 says w0" "same first" "short 3" "sleep 2500" "asleep 0" "tabs 25")
# What the user has dropped into a text is theirs too.
run sleeps-dropped "$evil/drag" < <(printf '%s\n' "title drag" "click 20 122 2" "sleep 700" "press 20 122" "move 60 124" "drags a picture|refused" "move 450 122" "drags a picture|taken" "release 450 122" "title ends move a[] b[words]" "process written"
    others 1 2; printf '%s\n' "short 3" "asleep 1" "sleep 2500" "asleep 1" "key 2 49 2" "title ends move a[] b[words]" "same written")
# A key that takes something away is the user's writing too, and so is what they choose in a page's list.
run sleeps-erased "$evil/sleeper?0" < <(printf '%s\n' "title 0 at 0 says -" "click 100 77" "key 14 8 0" "sleep 300" "process erased"
    others 1 2; printf '%s\n' "short 3" "asleep 1" "sleep 2500" "asleep 1" "key 2 49 2" "title 0 at 0 says -" "same erased")
run sleeps-chosen "$evil/lists" < <(printf '%s\n' "title lists" "click 100 117" "list 1|1|one/(two)/more:/three/four/-/five" "key 108 0 0" "list 1|4|one/(two)/more:/three/four/-/five" "still" "sleep 300" "key 28 13 0" "title took three" "process chosen"
    others 1 2; printf '%s\n' "short 3" "asleep 1" "sleep 2500" "asleep 1" "key 2 49 2" "title took three" "same chosen")
# So is a key that changes a control and writes nothing. One that only turns the page is not.
run sleeps-moved "$evil/sleeper?0" < <(printf '%s\n' "title 0 at 0 says -" "key 15 9 0" "sleep 300" "process moved"
    others 1 2 "key 109 0 0"; printf '%s\n' "short 3" "asleep 1" "sleep 2500" "asleep 1" "key 2 49 2" "title 0 at 0 says -" "same moved")
# A key that is held is asked each time it comes: when Ctrl goes up first, what began as "all of it" goes on as a letter. With Ctrl still down it writes nothing.
for how in sleeps-held sleeps-held-all; do run $how "$evil/sleeper?0" < <(printf '%s\n' "title 0 at 0 says -" "down 29 0 2" "down 30 1 2"
    if [ $how = sleeps-held ]; then printf '%s\n' "up 29 0" "again 30 97 0" "again 30 97 0"; else printf '%s\n' "again 30 1 2" "again 30 1 2" "up 29 0"; fi; printf '%s\n' "up 30 0" "sleep 300" "process held"
    others 1 2; if [ $how = sleeps-held ]; then printf '%s\n' "short 3" "asleep 1" "sleep 2500" "asleep 1" "key 2 49 2" "title 0 at 0 says -" "same held"; else printf '%s\n' "short 2" "asleep 2" "key 2 49 2" "line http://|evil.localhost|:$port/sleeper?0|open|here" "title 0 at 0 says -" "other held"; fi); done
# A page that is loading is not put aside, but one whose server never comes to an end is no better than others.
run sleeps-loading "$evil/stream" < <(printf '%s\n' "title stream" "process loading"; others 1 1; printf '%s\n' "short 40" "sleep 3000" "asleep 0" "sleep 20000" "asleep 1" "key 2 49 2" "line http://|evil.localhost|:$port/stream|open|here" "title stream" "other loading")
# What nobody could bring back stays: the answer to a form, a page that another one has written, and the two that know each other.
run sleeps-not "$evil/form" < <(printf '%s\n' "title form" "click 100 77" "title answer" "process answer" "key 20 20 2" "type bank.localhost:$port/act?w=open('about:blank');w.document.title='written'" "key 28 13 0"
    printf '%s\n' "title ready" "process pair" "click 600 300" "title written" "same pair"; others 1 24
    printf '%s\n' "asleep 2" "key 2 49 2" "title answer" "same answer" "key 3 50 2" "title ready" "same pair" "key 4 51 2" "title written" "same pair" "asleep 2")
run sleeps-gone "$evil/once?1" < <(echo "title once 1"; others 1 24; printf '%s\n' "asleep 1" "key 2 49 2" "trouble This page did not load" "line http://|evil.localhost|:$port/once?1|none|asked" "key 19 18 2" "sleep 500"
    printf '%s\n' "trouble This page did not load" "tabs 25")

# Workers that cannot run beside their page have processes of their own: four at most. Who comes fifth is told so after a second try, and gets one when a place is free
# again: its process ends five seconds after its last page has gone, and the place is kept for ten more.
workers() { echo "sh [ \$(pgrep -P \$BROWSER -f '^WebKitWebProcess ' | wc -l) = $1 ]"; }
run workers-apart "http://site1.localhost:$port/apart" < <(echo "title works 1"; workers 2
    for i in 2 3 4; do printf '%s\n' "key 20 20 2" "type site$i.localhost:$port/apart" "key 28 13 0" "title works 1"; done; workers 8
    printf '%s\n' "key 20 20 2" "type site5.localhost:$port/apart" "key 28 13 0" "title no worker" "sleep 3000" "title no worker"; workers 9
    printf '%s\n' "key 2 49 2" "key 17 23 2" "tabs 4" "key 5 52 2" "title no worker" "sleep 20000" "key 19 18 2" "title works 1"; workers 8)
# One that ends its process each time gets a new one four times, and then has to wait.
run workers-end "http://site1.localhost:$port/apart" <<'STEPS'
title works 1
sh (seen=; for i in $(seq 60); do for p in $(pgrep -P $BROWSER -f '^WebKitWebProcess '); do [ $p = $PAGE ] || case " $seen " in *" $p "*) ;; *) seen="$seen $p"; kill -9 $p;; esac; done; sleep .05; done; echo $seen | wc -w > worker-processes) &
sleep 8500
sh [ "$(cat worker-processes)" = 4 ]
sh kill -0 $PAGE
STEPS

# A key that is held.
run held-goes "$evil/act?setTimeout(()=>{location='$bank/window.html%23keys'},500)" <<'STEPS'
title ready
click 600 300
down 30 97 0
title the window's page
again 30 97 0
up 30 0
still
title the window's page
STEPS
run held "file://$page#keys" <<'STEPS'
title the window's page
click 600 500
down 30 97 0
title down KeyA a 65
again 30 97 0
title down KeyA a 65 again
up 30 0
key 20 20 2
key 20 20 2
tabs 3
down 17 23 2
again 17 23 2
again 17 23 2
up 17 0
tabs 2
STEPS
run held-ups "file://$page#ups" <<'STEPS'
title the window's page
click 600 500
down 30 97 0
key 38 12 2
title up KeyA a
up 30 0
key 1 27 0
down 48 98 0
lost
title up KeyB b
STEPS

run says "$page" <<'STEPS'
title the window's page
color 600 61 292d2b
key 38 12 2
type two words
key 28 13 0
notice This is not an address, and no search engine is named...
color 600 61 080a0b
key 1 27 0
notice
color 600 61 292d2b
STEPS
mkdir -p home-search/lib; printf '# mine\nsearch   http://localhost:%s/find?q=%%s\n' "$port" > home-search/lib/boosty
run search "$page" <<STEPS
goes two words => http://localhost:$port/find?q=two%20words
goes a&b=c#d+e%s => http://localhost:$port/find?q=a%26b%3Dc%23d%2Be%25s
title the window's page
key 38 12 2
type größe & maß?
key 28 13 0
title found: größe & maß?
STEPS
for bad in 'http://find.example/?q=%s' 'http://203.0.113.5/?q=%s' 'https://%s.example/' 'https://find.example/' 'https://find.example/%s?q=%s'; do
    n=$((${n:-0} + 1)); mkdir -p "home-search-$n/lib"; echo "search $bad" > "home-search-$n/lib/boosty"
    run "search-$n" "$page" <<< $'goes two words => !The search engine in ~/lib/boosty has to be...\ngoes evil => !The search engine in ~/lib/boosty has to be...'
done
# The first two frames may not open a page beside theirs: the one link goes on in the whole page, the other in its frame, whose scroll bar is cccccc then.
run behind "$bank/cookies" <<STEPS
title cookies: none
key 38 12 2
type evil.localhost:$port/links
key 28 13 0
title links
still
middle 100 77
notice A link of this kind opens in its own page only.
tabs 1
middle 100 157
title the window's page
tabs 1
key 38 12 2
type evil.localhost:$port/links
key 28 13 0
title links
still
middle 100 197
color 100 209 cccccc
tabs 1
key 38 12 2
type evil.localhost:$port/links
key 28 13 0
title links
still
middle 100 117
still
tabs 2
middle 100 237
still
tabs 3
key 4 51 2
title the window's page
key 3 50 2
title cookies: none
key 38 12 2
type bank.localhost:$port/cookies
key 28 13 0
title cookies: strict=1
STEPS
# A website is told who leads to it: nobody when the user has typed the address, and the page when its link was opened behind.
run behind-said "$bank/told" <<STEPS
title told: none
key 38 12 2
type evil.localhost:$port/links
key 28 13 0
title links
still
middle 100 277
still
tabs 2
middle 100 317
still
tabs 3
key 3 50 2
title told: cross-site
key 4 51 2
title told: same-origin
STEPS
# So it is each time that such a link's page is loaded, when its user asks for it once more: its process ended before the answer, or behind it, or is there.
run behind-again "$evil/links" <<STEPS
title links
middle 100 357
still
tabs 2
key 3 50 2
sleep 700
loading! 1
sh kill -9 \$PAGE
trouble This page did not load
key 19 18 2
title told: cross-site
trouble
STEPS
run behind-reload "$evil/links?ended" <<STEPS
title links
middle 100 397
still
tabs 2
key 3 50 2
title told: cross-site 1
still
sh kill -9 \$PAGE
trouble This page has ended
key 19 18 2
title told: cross-site 2
trouble
STEPS
run behind-reload-there "$evil/links?there" <<STEPS
title links
middle 100 397
still
tabs 2
key 3 50 2
title told: cross-site 1
still
key 19 18 2
title told: cross-site 2
STEPS
# The way led through another website and back: the address that is asked for once more shows nothing of that.
run behind-reload-round "$evil/links?round" <<STEPS
title links
middle 100 437
still
tabs 2
key 3 50 2
title told: cross-site 1
still
key 19 18 2
title told: cross-site 2
still
sh kill -9 \$PAGE
trouble This page has ended
key 19 18 2
title told: cross-site 3
trouble
STEPS
# A link's way leads through another website and back, at its first visit: the server is told of it, and the page that keeps a strict cookie does not get it before its address is typed.
run way-round "$evil/links?wayround" <<STEPS
title links
click 100 437
title told: cross-site 1
still
key 19 18 2
title told: cross-site 2
STEPS
run way-round-keeps "$evil/page?own,onclick=()=>fetch('/cookies').then(()=>location='/to?http://bank.localhost:$port/to?http://evil.localhost:$port/cookies')" <<STEPS
title own
click 600 300
title cookies: none
still
key 38 12 2
type evil.localhost:$port/cookies
key 28 13 0
title cookies: strict=1
STEPS
# A frame goes the same way in one process: its page is that of the website around it, which can read its title.
run way-round-frame "$evil/page?own,onclick=()=>fetch('/cookies').then(()=>{const%20f=document.createElement('iframe');f.onload=()=>document.title=f.contentDocument.title;f.src='/to?http://bank.localhost:$port/to?http://evil.localhost:$port/cookies';document.body.append(f)})" <<STEPS
title own
click 600 300
title cookies: none
still
key 38 12 2
type evil.localhost:$port/cookies
key 28 13 0
title cookies: strict=1
STEPS
# Each place of the history keeps what was said for it: two steps back is the link's page, and the one between was typed.
run behind-reload-steps "$evil/links?steps" <<STEPS
title links
click 100 397
title told: cross-site 1
sleep 500
key 38 12 2
type bank.localhost:$port/told?typed
key 28 13 0
title told: none
sleep 500
key 38 12 2
type evil.localhost:$port/second.html
key 28 13 0
title the second page
sleep 500
sh $others
sleep 300
key 105 0 4
key 105 0 4
title told: cross-site 2
sleep 500
key 106 0 4
title told: none
STEPS
# A tab that a website opened for its own page is that website's, each time.
run behind-reload-own "$evil/page?own,onclick=()=>open('/told?times-own')" <<STEPS
title own
click 600 300
title told: same-origin 1
still
key 19 18 2
title told: same-origin 2
still
sh kill -9 \$PAGE
trouble This page has ended
key 19 18 2
title told: same-origin 3
trouble
STEPS
# Without a way back to its opener the tab has a process of its own, and the browser sends its first request.
run behind-reload-own-alone "$evil/page?own,onclick=()=>open('/told?times-alone','','noopener')" <<STEPS
title own
click 600 300
title told: same-origin 1
still
key 19 18 2
title told: same-origin 2
STEPS
run behind-reload-own-keeps "$evil/page?own,onclick=()=>open('/cookies')" <<STEPS
title own
click 600 300
title cookies: none
still
key 19 18 2
title cookies: strict=1
STEPS
# The address was typed, and its server has moved the page within its website.
run behind-reload-moved "$evil/to?http://www.evil.localhost:$port/told?times-moved" <<STEPS
title told: none 1
still
key 19 18 2
title told: none 2
still
sh kill -9 \$PAGE
trouble This page has ended
key 19 18 2
title told: none 3
trouble
STEPS
run behind-reload-moved-keeps "$evil/to?http://www.evil.localhost:$port/cookies" <<STEPS
title cookies: none
still
key 19 18 2
title cookies: strict=1
STEPS
# Another website's link leads to a page that keeps a strict cookie. The page gets it when its address is typed, and not when the link's visit is loaded again.
run behind-reload-strict "$evil/links" <<STEPS
title links
click 100 117
title cookies: none
still
key 19 18 2
sleep 1500
title cookies: none
key 38 12 2
type bank.localhost:$port/cookies
key 28 13 0
title cookies: strict=1
still
sh kill -9 \$PAGE
trouble This page has ended
key 19 18 2
title cookies: strict=1
trouble
STEPS
# An address that its user typed and gave up leaves nothing behind on the page that stays.
run behind-reload-stopped "$evil/links?stopped" <<STEPS
title links
click 100 397
title told: cross-site 1
sleep 500
key 38 12 2
type bank.localhost:$port/never
key 28 13 0
line http://|bank.localhost|:$port/never|none|asked
key 1 27 0
line http://|bank.localhost|:$port/told?timesstopped|open|here
key 19 18 2
title told: cross-site 2
still
sh kill -9 \$PAGE
trouble This page has ended
key 19 18 2
title told: cross-site 3
trouble
STEPS

# What a page asks its user, and what the browser asks for it. "WHO|THE PAGE'S WORDS|A WARNING|FIELDS|THE FIELD THAT IS WRITTEN IN|BUTTONS"; an answer counts when the box has been
# there for half a second. While it is there the page gets nothing.
tls=https://evil.localhost:$(sed -nE 's/^tls ([0-9]+)$/\1/p' server.out)
known=https://known.localhost:$(sed -nE 's/^known ([0-9]+) .*$/\1/p' server.out); export roots=/etc/ssl/certs/ca-certificates.crt
run asks-alert "$evil/act?onkeydown=()=>document.title='key';alert('One\nTwo');setTimeout(()=>document.title+=' after',500)" <<'STEPS'
title ready
click 600 300
sees evil.localhost says|One/Two|||0|Go on
down 28 13 0
asks! evil.localhost says|One/Two|||0|Go on
sleep 700
again 28 13 0
asks! evil.localhost says|One/Two|||0|Go on
up 28 0
shot asks-alert.png
whole
key 30 97 0
click 600 500
key 28 13 0
asks
title ready after
asks
STEPS
run asks-confirm "$evil/act?document.title=confirm('Really?')+' '+(window.n=(window.n||0)+1)" <<'STEPS'
title ready
click 600 300
asks evil.localhost says|Really?|||0|Yes/No
sleep 600
key 28 13 0
title true 1
click 600 300
asks evil.localhost says|Really?|||0|Yes/No/No more of these
shot asks-confirm.png
sleep 600
key 1 27 0
title false 2
click 600 300
asks evil.localhost says|Really?|||0|Yes/No/No more of these
sleep 600
click 40 134
title true 3
click 600 300
asks evil.localhost says|Really?|||0|Yes/No/No more of these
sleep 600
key 28 13 2
title false 4
click 600 300
title false 5
asks
STEPS
run asks-prompt "$evil/act?document.title='got:'+prompt('Name?','Cat')" <<'STEPS'
title ready
click 600 300
asks evil.localhost says|Name?||Cat|1|Send/Send nothing
type Eve
asks evil.localhost says|Name?||Eve|1|Send/Send nothing
shot asks-prompt.png
sleep 600
key 28 13 0
title got:Eve
click 600 300
asks evil.localhost says|Name?||Cat|1|Send/Send nothing/No more of these
sleep 600
key 1 27 0
title got:null
STEPS
# The box makes room for a line of the browser's, and its own line of text has a caret only while it gets the keys. Each time all of it is painted once more.
run asks-moves "$evil/act?prompt('Name?','Cat')" <<'STEPS'
title ready
click 600 300
asks evil.localhost says|Name?||Cat|1|Send/Send nothing
key 38 12 2
still
whole
type 3.14
key 28 13 0
notice This is not an address...
still
whole
key 1 27 0
notice
still
whole
focus 0
still
whole
STEPS
# Whoever presses again and again, a third of a second apart, was at it before the box came: none of that answers it, a press after a pause does. Keys first, then clicks.
run asks-rhythm "$evil/act?document.title=confirm('Really?')+' '+(window.n=(window.n||0)+1)" <<'STEPS'
title ready
click 600 300
sees evil.localhost says|Really?|||0|Yes/No
key 28 13 0
sleep 300
key 28 13 0
sleep 300
key 28 13 0
sleep 300
key 28 13 0
sleep 100
asks! evil.localhost says|Really?|||0|Yes/No
sleep 700
key 28 13 0
title true 1
click 600 300
sees evil.localhost says|Really?|||0|Yes/No/No more of these
click 40 134
sleep 300
click 40 134
sleep 300
click 40 134
sleep 300
click 40 134
sleep 100
asks! evil.localhost says|Really?|||0|Yes/No/No more of these
sleep 700
click 40 134
title true 2
asks
STEPS
# A box that comes back before its user's eyes is a new one for their hands: from another tab, and from another window.
run asks-returns "$evil/act?document.title=confirm('Really?')+' '+(window.n=(window.n||0)+1)" <<'STEPS'
title ready
click 600 300
asks evil.localhost says|Really?|||0|Yes/No
key 20 20 2
title New page
key 2 49 2
key 28 13 0
sleep 100
asks! evil.localhost says|Really?|||0|Yes/No
sleep 700
focus 0
sleep 700
focus 1
key 28 13 0
sleep 100
asks! evil.localhost says|Really?|||0|Yes/No
sleep 700
key 28 13 0
title true 1
STEPS
# And it is not there before it has been painted: whoever still sees the other page answers nothing.
run asks-returns-late "$evil/act?document.title=confirm('Really?')+' '+(window.n=(window.n||0)+1)" <<'STEPS'
title ready
click 600 300
asks evil.localhost says|Really?|||0|Yes/No
key 20 20 2
title New page
picture 0
key 2 49 2
sleep 700
key 28 13 0
picture 1
sleep 100
asks! evil.localhost says|Really?|||0|Yes/No
sleep 700
key 28 13 0
title true 1
STEPS
# The third way to come to a box: out of the address line.
run asks-line "$evil/act?setTimeout(()=>{document.title=confirm('Really?')},1000)" <<'STEPS'
title ready
click 600 300
key 38 12 2
sees evil.localhost says|Really?|||0|Yes/No
sleep 800
key 1 27 0
key 28 13 0
sleep 100
asks! evil.localhost says|Really?|||0|Yes/No
sleep 700
key 28 13 0
title true
STEPS
# A notice moves the box. Who writes in it goes on, and who aims at a button aims anew.
run asks-moved "$evil/act?document.title='got:'+prompt('Name?','Cat')" <<'STEPS'
title ready
clipboard dead
click 600 300
asks evil.localhost says|Name?||Cat|1|Send/Send nothing
key 47 22 2
notice The clipboard does not answer.
sleep 100
type Eve
click 400 72
notice
sleep 100
asks! evil.localhost says|Name?||Eve|1|Send/Send nothing
click 40 166
sleep 100
asks! evil.localhost says|Name?||Eve|1|Send/Send nothing
sleep 700
click 40 166
title got:Eve
STEPS
run asks-ends "$evil/act?alert('x')" <<'STEPS'
title ready
click 600 300
asks evil.localhost says|x|||0|Go on
sh kill -9 $PAGE
trouble This page has ended
asks
key 19 18 2
title ready
asks
STEPS
run asks-behind "$evil/act?setTimeout(()=>{alert('Here');document.title='done'},1500)" <<'STEPS'
title ready
click 600 300
key 20 20 2
title New page
tabs 2
color 227 14 c7b98b
asks
shot asks-behind.png
key 2 49 2
asks evil.localhost says|Here|||0|Go on
sleep 600
key 28 13 0
title done
STEPS
run asks-leave "$evil/leaves" <<STEPS
title leaves
click 600 300
key 38 12 2
type evil.localhost:$port/window.html
key 28 13 0
asks This page may hold something that you have not saved.||||0|Leave it/Stay
shot asks-leave.png
sleep 600
key 1 27 0
asks
loading 0
line http://|evil.localhost|:$port/leaves|open|here
key 38 12 2
type bank.localhost:$port/window.html
key 28 13 0
asks This page may hold something that you have not saved.||||0|Leave it/Stay
# Longer than a page may be silent.
sleep 6000
asks This page may hold something that you have not saved.||||0|Leave it/Stay
key 1 27 0
asks
loading 0
trouble
line http://|evil.localhost|:$port/leaves|open|here
still
key 38 12 2
type bank.localhost:$port/window.html
key 28 13 0
asks This page may hold something that you have not saved.||||0|Leave it/Stay
sleep 600
key 28 13 0
title the window's page
asks
STEPS
# Whoever thinks for ever about being left is left.
run asks-stuck "$evil/stuck" <<STEPS
title stuck
click 600 300
key 38 12 2
type bank.localhost:$port/window.html
key 28 13 0
sleep 4000
line! http://|bank.localhost|:$port/window.html|open|here
title the window's page
asks
STEPS
run asks-close "$evil/leaves" <<'STEPS'
title leaves
click 600 300
key 20 20 2
title New page
tabs 2
key 2 49 2
title leaves
key 17 23 2
asks This page may hold something that you have not saved.||||0|Leave it/Stay
sleep 600
key 1 27 0
asks
sleep 500
tabs 2
key 17 23 2
asks This page may hold something that you have not saved.||||0|Leave it/Stay
key 17 23 2
title New page
tabs 1
STEPS
# Four files are waiting for an answer, and the page's wish to be asked about has its place beside them: it comes when they are answered.
run asks-full "$evil/many?leaves" <<'STEPS'
title many
key 20 20 2
title New page
tabs 2
key 2 49 2
title many
click 600 300
title asked
asks evil.localhost gives you a file of 1 byte|||f1|...
key 17 23 2
sleep 600
key 1 27 0
asks evil.localhost gives you a file of 1 byte|||f2|...
sleep 600
key 1 27 0
asks evil.localhost gives you a file of 1 byte|||f3|...
sleep 600
key 1 27 0
asks evil.localhost gives you a file of 1 byte|||f4|...
sleep 600
key 1 27 0
asks This page may hold something that you have not saved.||||0|Leave it/Stay
tabs 2
sleep 600
key 28 13 0
tabs 1
title New page
STEPS
# The page ends while its user is asked whether to leave it. They have asked for another one, and get it.
run asks-leave-ended "$evil/leaves" <<STEPS
title leaves
click 600 300
key 38 12 2
type bank.localhost:$port/window.html
key 28 13 0
asks This page may hold something that you have not saved.||||0|Leave it/Stay
sh kill -9 \$PAGE
title the window's page
asks
trouble
STEPS
# Who has enough of a page's questions is not asked those that waited.
run asks-enough "$evil/many" <<'STEPS'
title many
click 600 300
title asked
asks evil.localhost gives you a file of 1 byte|||f1|1|Save/Do not save
sleep 600
key 1 27 0
asks evil.localhost gives you a file of 1 byte|||f2|1|Save/Do not save/No more of these
sleep 600
key 28 13 2
asks
sleep 700
asks
saves
STEPS
# A frame speaks for itself, and in whose page it does is said too.
run asks-framed "$bank/framed?evil.localhost:$port/act?alert('Hello')" <<'STEPS'
title news
click 600 300
asks evil.localhost, in a page of bank.localhost, says|Hello|||0|Go on
STEPS
# What the user can do is in sight, however low the window is and however much the page says.
run asks-low "$evil/act?alert('1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n11\n12')" <<'STEPS'
size 600 260
title ready
click 300 200
asks evil.localhost says|1/2/3/4/5/…|||0|Go on
shot asks-low.png
sleep 600
key 28 13 0
asks
STEPS
run asks-again "$evil/form?count" <<'STEPS'
title form
click 100 77
title answer 1
key 19 18 2
asks This page was the answer to a form.||To see it again, the form has to be sent again...
shot asks-again.png
sleep 600
key 1 27 0
asks
sleep 700
title answer 1
loading 0
key 19 18 2
asks This page was the answer to a form...
sleep 600
key 28 13 0
title answer 2
STEPS
# The answer of a form that loads itself anew does not take from its user what they have asked for since: it is not even asked about.
run asks-own "$evil/sends?/got?setTimeout(()=>location.reload(),2500)" <<STEPS
title sends
click 600 300
title got 1 nothing
key 38 12 2
type bank.localhost:$port/half?1,6000
key 28 13 0
line http://|bank.localhost|:$port/half?1,6000|none|asked
sleep 3500
asks
line http://|bank.localhost|:$port/half?1,6000|none|asked
title half
line http://|bank.localhost|:$port/half?1,6000|open|here
STEPS
run asks-login "$evil/secret" <<'STEPS'
asks evil.localhost wants to know who you are|It calls this place “Your bank”.|Name and password travel unencrypted: others may read them on the way.|,0|1|Send/Send nothing
type cat
key 15 9 0
type wrong
asks evil.localhost wants to know who you are|It calls this place “Your bank”.|Name and password travel unencrypted: others may read them on the way.|cat,5|2|Send/Send nothing
shot asks-login.png
sleep 600
key 28 13 0
asks evil.localhost wants to know who you are|It calls this place “Your bank”.|It did not take that name and password.|,0|1|Send/Send nothing
sleep 600
type cat
key 28 13 0
type right
key 28 13 0
title secret cat
key 19 18 2
sleep 700
title secret cat
asks
STEPS
run asks-login-not "$evil/secret" <<'STEPS'
asks evil.localhost wants to know...
sleep 600
key 1 27 0
title refused nobody
asks
key 19 18 2
asks evil.localhost wants to know...
sleep 600
type x
key 28 13 0
key 28 13 0
asks evil.localhost wants to know who you are|It calls this place “Your bank”.|It did not...
sleep 600
type y
key 28 13 0
key 28 13 0
sleep 300
asks evil.localhost wants to know who you are|It calls this place “Your bank”.|It did not...
sleep 600
type z
key 28 13 0
key 28 13 0
title refused z:
asks
STEPS
run asks-frame "$bank/framed?evil.localhost:$port/secret" <<'STEPS'
title news
asks evil.localhost wants to know who you are...
STEPS
# A narrow window: the buttons go on in a second row, where a click finds them too, and nothing is cut.
run asks-narrow "$evil/act?alert('One');alert('Two');alert('Three');document.title='done'" <<'STEPS'
size 300 500
title ready
click 150 300
asks evil.localhost says|One|||0|Go on
sleep 600
key 28 13 0
asks evil.localhost says|Two|||0|Go on/No more of these
shot asks-narrow.png
sleep 600
click 60 168
asks
title done
STEPS
# The window grows wider, and the buttons jump up to where the words have been.
run asks-wider "$evil/act?document.title=confirm('Really?%20'.repeat(8))" <<'STEPS'
size 300 500
title ready
click 150 300
asks evil.localhost says...
sleep 700
size 960 640
sees evil.localhost says...
click 40 134
sleep 100
asks! evil.localhost says...
sleep 700
click 40 134
title true
STEPS
# So do who asks and what the browser warns of.
run asks-narrow-login "$evil/secret" <<'STEPS'
size 240 560
asks evil.localhost wants to know who you are|It calls this place “Your/bank”.|Name and password travel unencrypted: others may read them on the way.|,0|1|Send/Send nothing
shot asks-narrow-login.png
sleep 600
type cat
key 28 13 0
type right
key 28 13 0
title secret cat
asks
STEPS
# A website that asks for names again and again is asked to be quiet as well. A file has a place of its own beside four of those, and is asked about after them.
run asks-room "$evil/secrets?file" <<'STEPS'
title secrets
asks evil.localhost wants to know who you are|...
sleep 3500
key 1 27 0
asks evil.localhost wants to know who you are|...
key 1 27 0
asks evil.localhost wants to know who you are|...
key 1 27 0
asks evil.localhost wants to know who you are|...
key 1 27 0
asks evil.localhost gives you a file of 17 kB|||own.txt|1|Save/Do not save/No more of these
sleep 600
key 1 27 0
asks
saves
STEPS
# Whoever has enough of it has it of the file as well, for the same page asks.
run asks-room-quiet "$evil/secrets?file" <<'STEPS'
title secrets
asks evil.localhost wants to know who you are|...
sleep 3500
key 1 27 0
asks evil.localhost wants to know who you are|...
sleep 700
key 28 13 2
asks
sleep 500
asks
saves
STEPS
# A page that goes back to the answer of a form by itself, over and over. What the engine kept of that page is forgotten first, or it would need no form.
run asks-own-again "$evil/sends?/got?setTimeout(()=>{location='/page?back,setInterval(()=>history.back(),4000)'},1500)" <<'STEPS'
title sends
click 600 300
title back
short 1
asks This page was the answer to a form.||To see it again, the form has to be sent again, and what it did may happen a second time.||0|Send again/Not now
sleep 600
key 1 27 0
asks
asks This page was the answer to a form.||To see it again, the form has to be sent again, and what it did may happen a second time.||0|Send again/Not now/No more of these
sleep 600
key 28 13 2
asks
sleep 5000
asks
title back
STEPS
# The process that was to show the next page ends while the user is asked: another one is taken, and nobody is asked again.
run asks-leave-dies "$evil/leaves" <<STEPS
title leaves
click 600 300
key 38 12 2
type bank.localhost:$port/window.html
key 28 13 0
asks This page may hold something that you have not saved.||||0|Leave it/Stay
sh n=0; for p in \$(pgrep -P \$BROWSER -f '^WebKitWebProcess '); do [ \$p = \$PAGE ] || { kill -9 \$p && n=1; }; done; [ \$n = 1 ]
sleep 700
asks This page may hold something that you have not saved.||||0|Leave it/Stay
key 28 13 0
title the window's page
asks
trouble
line http://|bank.localhost|:$port/window.html|open|here
STEPS
# A notice goes and the box moves up. A click where a button is now, before that has been painted, answers nothing.
run asks-unpainted "$evil/act?document.title='got:'+prompt('Name?','Cat')" <<'STEPS'
title ready
clipboard dead
click 600 300
asks evil.localhost says|Name?||Cat|1|Send/Send nothing
key 47 22 2
notice The clipboard does not answer.
still
sleep 700
picture 0
click! 400 72
notice!
click! 40 166
picture 1
sleep 100
asks! evil.localhost says|Name?||Cat|1|Send/Send nothing
sleep 700
click 40 166
title got:Cat
STEPS
run asks-most "$evil/secrets" < <(echo "title secrets"; for i in 1 2 3 4; do printf '%s\n' "asks evil.localhost wants to know who you are..." "sleep 700" "key 1 27 0"; done; printf '%s\n' "sleep 300" "asks")
run asks-proof "$tls/window.html" <<'STEPS'
trouble This page did not load
because The server did not prove...
asks
STEPS
run sleeps-waits "$evil/page?later,a=document.createElement('a');a.href='/slowly?50000,late.txt';a.download='';onload=()=>a.click()" < <(printf '%s\n' "title later" "process waiting"; others 1 2
    printf '%s\n' "short 3" "asleep 1" "sleep 2500" "asleep 1" "sleep 29000" "short 1" "asleep 2" "sleep 14000" "key 2 49 2" "asks evil.localhost gives you a file of 17 kB|||late.txt|1|Save/Do not save" "sleep 600" "key 28 13 0" "saves late.txt|in ~/downloads")
# Sleep gives up no file: five wait, one of the page before and four of the one that is there, their server answers while the tab sleeps, and all five are asked about.
run sleeps-five "$evil/hands?45000:a.txt|/hands?45000:b.txt,45000:c.txt,45000:d.txt,45000:e.txt|stay" < <(printf '%s\n' "title hands" "sleep 3000" "process five"; others 1 2; printf '%s\n' "sleep 31000" "short 1" "asleep 1" "sleep 16000" "asleep 1" "key 2 49 2" "title hands again" "other five" "notice!"
    for n in a b c d e; do printf '%s\n' "asks evil.localhost gives you a file of 17 kB|||$n.txt|1|Save/Do not save..." "key 1 27 0"; done; echo asks)
# One file after the other keeps nobody awake either.
run sleeps-files "$evil/page?often,if(sessionStorage.n)document.title='often%20again';sessionStorage.n=1;f=()=>{a=document.createElement('a');a.href='/waits?'+Math.random();a.download='';a.click()};onload=f;setInterval(f,25000)" < <(printf '%s\n' "title often" "process often"; others 1 2; printf '%s\n' "sleep 66000" "short 1" "asleep 1" "key 2 49 2" "title often again" "other often")
# While a worker makes the file that its user has said Save to, its tab stays.
run sleeps-worker "$evil/makes?1000000000,1000000000,ever" < <(printf '%s\n' "title makes files" "process makes" "click 600 300" "asks evil.localhost gives you a file|||made.txt|1|Save/Do not save" "sleep 600" "key 28 13 0"; others 1 2; printf '%s\n' "sleep 31000" "short 1" "asleep 1" "key 2 49 2" "title makes files" "same makes" "click 545 617" "saves")
run sleeps-asked "$evil/act?setTimeout(()=>{alert('Wait');document.title='woken'},1000)" < <(printf '%s\n' "title ready" "process asking" "click 600 300"; others 1 24
    printf '%s\n' "asleep 1" "key 2 49 2" "asks evil.localhost says|Wait|||0|Go on" "same asking" "sleep 600" "key 28 13 0" "title woken")

# A list: its keys, its mouse, and that it is not chosen from in the moment in which it comes.
run lists "$evil/lists" <<'STEPS'
title lists
click 100 117
list 1|1|one/(two)/more:/three/four/-/five
key 28 13 0
key 108 0 0
list 1|4|one/(two)/more:/three/four/-/five
shot lists.png
still
key 28 13 0
list
title took three
click 100 117
list 1|4|one/(two)/more:/three/four/-/five
key 33 102 0
list 1|5|one/(two)/more:/three/four/-/five
key 1 27 0
list
still
title took three
click 100 117
list 1|4|one/(two)/more:/three/four/-/five
click 600 117
list
still
title took three
click 100 117
list 1|4|one/(two)/more:/three/four/-/five
still
click 100 287
list
title took five
STEPS
# A press that began before the list could be read chooses nothing, however late it ends; the next one does.
run menu-late "$evil/lists" <<'STEPS'
title lists
click 100 117
list 1|1|one/(two)/more:/three/four/-/five
press 100 287
sleep 900
release 100 287
sleep 700
list 1|7|one/(two)/more:/three/four/-/five
title lists
click 100 287
list
title took five
STEPS
# The hand that opens a list trembles: two points beside where it went down is the same place, and nothing is chosen.
run menu-trembles "$evil/lists" <<'STEPS'
title lists
press 100 131
list 1|1|one/(two)/more:/three/four/-/five
sleep 700
release 100 134
sleep 300
list 1|1|one/(two)/more:/three/four/-/five
key 1 27 0
list
STEPS
# A press beside a page's list closes it: over the page it is nobody else's, anywhere else it does what it says there.
run lists-again "$evil/lists?100" <<'STEPS'
title lists
key 20 20 2
title New page
key 2 49 2
title lists
click 100 117
list 1|1|number 1/number 2/number 3/...
click 600 400
list
sleep 1500
list
still
click 100 117
list 1|1|number 1/number 2/number 3/...
click 400 15
title New page
list
tabs 2
STEPS
# Where the window is too low for one line of a list there is none, and none that waits for more room. Where there is room again the next press has one.
run lists-low "$evil/lists?0,0" <<'STEPS'
size 960 80
title lists
click 100 70
sleep 700
list
size 960 640
sleep 300
list
click 100 77
list 1|1|one/(two)/more:/three/four/-/five
STEPS
# A page that thinks for longer than its user remembers what they pressed: no list of its own after five seconds, and none of the browser's after two.
run lists-slow "$evil/page?slow,document.body.innerHTML='<select%20style=position:fixed;left:20px;top:100px;width:300px;height:30px><option>one<option>two</select>';onmousedown=()=>{e=performance.now()+5600;while(performance.now()<e);document.title='shown'}" <<'STEPS'
title slow
still
click 100 177
title shown
sleep 800
list
STEPS
run menu-slow "$evil/page?slow,oncontextmenu=()=>{e=performance.now()+2500;while(performance.now()<e);document.title='shown'}" <<'STEPS'
title slow
right 600 300
title shown
sleep 800
list
STEPS
# A long one is as high as the page's place and never higher: the address line stays the browser's.
run lists-long "$evil/lists?200,530" <<'STEPS'
title lists
color 600 35 121516
click 100 607
list 1|1|number 1/number 2/number 3/number 4/number 5/number 6/number 7/number 8/number 9/number 10/number 11/number 12/number 13/number 14/number 15/number 16/number 17/number 18/number 19/number 20
color! 200 35 121516
shot lists-long.png
wheel 100 300 -2
list 7|10|number 1/number 2/number 3/number 4/number 5/number 6/number 7/number 8/number 9/number 10/number 11/number 12/number 13/number 14/number 15/number 16/number 17/number 18/number 19/number 20
key 20 116 2
tabs 2
list
STEPS
# What the browser says is never below a page's list: the list goes when it comes, and has its place under what stays, as the finder does.
run lists-notice "$evil/hoards" <<'STEPS'
title hoards
click 100 607
list 1|1|number 1/number 2/number 3/...
notice Four files of this page are waiting already, so Boosty has refused one more.
list
still
color 200 87 c7b98b
key 33 6 2
find ||keys
click 100 607
list 1|1|number 1/number 2/number 3/...
still
color! 200 75 eef4ee
shot lists-notice.png
STEPS
run menu "$evil/lists" <<'STEPS'
title lists
right 600 117
list 1|0|Open in a tab behind/Copy the address/-/(Back)/(Forward)/Reload
key 108 0 0
list 1|1|Open in a tab behind/Copy the address/-/(Back)/(Forward)/Reload
shot menu.png
still
sleep 300
key 28 13 0
list
still
tabs 2
title lists
key 3 50 2
title the window's page
key 2 49 2
title lists
right 600 300
list 1|0|(Back)/(Forward)/Reload
key 1 27 0
list
STEPS

# Words that are looked for. The page gets none of the keys, and which place of how many it is comes out right whichever way the words became what they are.
run find "$evil/words" <<'STEPS'
title words
key 33 6 2
find ||keys
type need
find need|1 of 5|keys
type le
find needle|1 of 5|keys
still
shot find.png
# The one that the user is at has a darker mark than the others.
color 60 164 e6e600
color 60 196 ffff00
key 28 13 0
find needle|2 of 5|keys
key 28 13 0
find needle|3 of 5|keys
title at 1
key 28 13 0
find needle|4 of 5|keys
title at 2
key 28 13 1
find needle|3 of 5|keys
title at 1
key 61 0 0
find needle|4 of 5|keys
key 34 7 2
find needle|5 of 5|keys
title at 3
still
shot find-frame.png
key 28 13 0
find needle|1 of 5|keys
title at 0
type s
find needles|not here|keys
key 14 8 0
find needle|1 of 5|keys
still
key 1 27 0
find
still
shot find-over.png
type x
title typed x
STEPS
# The finder is of one page. The words stay, and the next page is not asked for them before its user says so.
run find-ends "$evil/words" <<'STEPS'
title words
key 33 6 2
type needle
find needle|1 of 5|keys
click 600 400
find needle|1 of 5|
type y
title typed y
click 700 73
find needle|1 of 5|keys
key 38 12 2
find needle|1 of 5|keys
type 3.14
key 28 13 0
notice This is not an address...
still
whole
key 1 27 0
notice
still
whole
key 19 18 2
find
title words
key 33 6 2
find needle||keys
still
find needle||keys
key 28 13 0
find needle|1 of 5|keys
key 20 20 2
tabs 2
find
key 1 27 0
key 33 6 2
find
STEPS

# Files are saved after a question only, whole, below a name that was free; and what the sender calls a file is no place.
run saves "$evil/files" <<'STEPS'
title files
click 100 75
asks evil.localhost gives you a file of 17 kB|||report.txt|1|Save/Do not save
still
shot saves-asks.png
sleep 600
key 28 13 0
asks
saves report.txt|in ~/downloads
click 100 75
asks evil.localhost gives you a file of 17 kB|||report.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves report.txt|in ~/downloads/report (2).txt|in ~/downloads
click 100 115
asks evil.localhost gives you a file of 18 bytes|||note: all.txt|1|Save/Do not save/No more of these
type ../../up/.made.txt
sleep 600
key 28 13 0
saves report.txt|in ~/downloads/report (2).txt|in ~/downloads/made.txt|in ~/downloads
still
shot saves.png
whole
title files
tabs 1
STEPS
run saves-names "$evil/file?..%2F..%2F.profile" <<STEPS
asks evil.localhost gives you a file of 17 kB|||profile|1|Save/Do not save
sleep 600
key 1 27 0
asks
saves
key 38 12 2
type evil.localhost:$port/odd
key 28 13 0
asks evil.localhost gives you a file of 700 bytes|||odd|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves odd|in ~/downloads
STEPS
# Letters that nobody sees are no name.
run saves-unseen "$evil/act?a=document.createElement('a');a.href=URL.createObjectURL(new Blob(['x']));a.download='\u3164\u115f\u2800\u3000';a.click()" <<'STEPS'
title ready
click 600 300
asks evil.localhost gives you a file of 1 byte|||file|1|Save/Do not save
STEPS
# The page has gone on, and the question stands: it is about a file of the user's.
run saves-goes "$evil/goes?/second.html" <<STEPS
title goes
click 600 300
asks evil.localhost gives you a file of 17 kB|||left.txt|1|Save/Do not save
title the second page
sleep 700
asks! evil.localhost gives you a file of 17 kB|||left.txt|1|Save/Do not save
key 28 13 0
saves left.txt|in ~/downloads
STEPS
# Servers that never answer keep the places of their own page alone, and none when it has gone.
run saves-waits "$evil/~saves-waits/hoards" <<STEPS
title hoards
click 600 300
title asked
notice Four files of this page are waiting already, so Boosty has refused one more.
asks
saves
key 20 20 2
type evil.localhost:$port/~saves-waits/waiting
key 28 13 0
title 4 wait
key 20 20 2
type evil.localhost:$port/file?other.txt
key 28 13 0
asks evil.localhost gives you a file of 17 kB|||other.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves other.txt|in ~/downloads
key 2 49 2
title asked
key 17 23 2
key 2 49 2
title 0 wait
STEPS
# Who writes an address into a tab that a page has opened for a file keeps it, and so does who has done something there.
run saves-written "$evil/act?window.open('/slowly?2500,late.txt')" <<STEPS
title ready
click 600 300
tabs 2
key 38 12 2
type bank
asks evil.localhost gives you a file of 17 kB|||late.txt|1|Save/Do not save
sleep 500
tabs 2
STEPS
# The same while the tab still waits for a page.
run saves-made-early "$evil/act?w=open('/never');w.document.write('%3Ca style=position:fixed;inset:0 href=/file?made.txt%3Efile%3C/a%3E')" <<STEPS
title ready
click 600 300
tabs 2
sleep 500
click 600 300
asks evil.localhost gives you a file of 17 kB|||made.txt|1|Save/Do not save
sleep 500
tabs 2
STEPS
run saves-made "$evil/act?w=open('');w.document.write('%3Ca style=position:fixed;inset:0 href=/file?made.txt%3Efile%3C/a%3E')" <<STEPS
title ready
click 600 300
tabs 2
sleep 500
click 600 300
asks evil.localhost gives you a file of 17 kB|||made.txt|1|Save/Do not save
sleep 500
tabs 2
STEPS
# A tab that was opened for a file alone does not stay, whoever opened it.
run saves-link "$evil/files" <<'STEPS'
title files
click 100 155
asks evil.localhost gives you a file of 17 kB|||beside.txt|1|Save/Do not save
tabs 1
sleep 600
key 28 13 0
saves beside.txt|in ~/downloads
middle 100 75
asks evil.localhost gives you a file of 17 kB|||report.txt|1|Save/Do not save/No more of these
tabs 1
sleep 600
key 28 13 0
saves beside.txt|in ~/downloads/report.txt|in ~/downloads
title files
STEPS
# What does not come whole is not there, and what the user ends does not come.
# Who tells first of such a file, the network's process or the end of the tab's load, is a matter of luck. So six of them: the question stands where the link is each time, and no tab stays.
run saves-behind "$evil/files" < <(echo "title files"; for i in {1..6}; do
    printf '%s\n' "middle 100 75" "asks evil.localhost gives you a file of 17 kB|||report.txt|1|Save/Do not save$([ $i = 1 ] || echo '/No more of these')" "tabs 1" "sleep 600" "key 1 27 0" "asks"; done; printf '%s\n' "tabs 1" "title files")
# A file from another website: the process that asked for it ends as soon as it is one, often before the browser hears that the file has begun. It comes each time.
run saves-elsewhere "$evil/page?asks,document.body.innerHTML='%3Ca style=position:fixed;inset:0 href=http://bank.localhost:$port/file?theirs.txt%3Etheirs%3C/a%3E'" < <(echo "title asks"; for i in {1..6}; do
    printf '%s\n' "click 600 300" "asks bank.localhost gives you a file of 17 kB|||theirs.txt|1|Save/Do not save$([ $i = 1 ] || echo '/No more of these')" "tabs 1" "sleep 600" "key $([ $i = 6 ] && echo 28 13 || echo 1 27) 0"; done; printf '%s\n' "saves theirs.txt|in ~/downloads" "title asks")
# What the user has asked for in such a tab themselves is theirs: it stays, and the question is there.
run saves-typed "$evil/page?asks,document.body.innerHTML='%3Ca style=position:fixed;inset:0 href=/never%3Enever%3C/a%3E'" <<STEPS
title asks
middle 600 300
sleep 700
tabs 2
key 3 50 2
line http://|evil.localhost|:$port/never|none|asked
key 38 12 2
type evil.localhost:$port/file?typed.txt
key 28 13 0
asks evil.localhost gives you a file of 17 kB|||typed.txt|1|Save/Do not save
tabs 2
sleep 600
key 1 27 0
asks
tabs 2
STEPS
# Whoever looks at such a tab when its file comes gets to the question, and not to the tab that happens to stand beside it.
run saves-seen "$evil/page?asks,document.body.innerHTML='%3Ca style=position:fixed;inset:0 href=/slowly?2500,late.txt%3Elate%3C/a%3E'" <<STEPS
title asks
key 20 20 2
title New page
key 2 49 2
title asks
middle 600 300
sleep 500
tabs 3
key 3 50 2
line http://|evil.localhost|:$port/slowly?2500,late.txt|none|asked
asks evil.localhost gives you a file of 17 kB|||late.txt|1|Save/Do not save
title asks
tabs 2
sleep 600
key 1 27 0
asks
STEPS
# A tab with nothing but a question in it: whoever comes back to it answers that, and does not write an address.
run saves-back "$evil/second.html" <<STEPS
title the second page
key 20 20 2
title New page
type evil.localhost:$port/file?back.txt
key 28 13 0
asks evil.localhost gives you a file of 17 kB|||back.txt|1|Save/Do not save
sleep 1000
key 2 49 2
title the second page
key 3 50 2
asks evil.localhost gives you a file of 17 kB|||back.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves back.txt|in ~/downloads
STEPS
# A file that was lost before anybody could be asked about it has no question any more, and its tab closes like any other.
run saves-lost-closed "$evil/page?asks,document.body.innerHTML='%3Ca style=position:fixed;inset:0 download=x href=/gone%3Egone%3C/a%3E'" <<STEPS
title asks
key 20 20 2
title New page
key 2 49 2
title asks
click 600 300
saves gone|Not saved: it broke off
key 17 23 2
title New page
tabs 1
saves gone|Not saved: it broke off
still
STEPS
# The page that gave a file closes itself: the question is its user's, and goes on in the tab that opened it, with the name that they have written. Nobody is left to be quiet.
run saves-shuts "$evil/act?window.open('/shuts?2,/file?own.txt')" <<STEPS
title ready
click 600 300
title shuts
tabs 2
still
click 600 300
asks evil.localhost gives you a file of 17 kB|||own.txt|1|Save/Do not save
key 1 27 0
asks
click 600 300
asks evil.localhost gives you a file of 17 kB|||own.txt|1|Save/Do not save/No more of these
shot saves-shuts.png
type mine.txt
title ready
tabs 1
asks evil.localhost gives you a file of 17 kB|||mine.txt|1|Save/Do not save
sleep 600
key 28 13 0
asks
saves mine.txt|in ~/downloads
STEPS
# The same with a server that answers when the page has gone.
run saves-shuts-late "$evil/act?window.open('/shuts?1,/slowly?5000,late.txt')" <<STEPS
title ready
click 600 300
title shuts
still
click 600 300
title ready
tabs 1
asks
asks evil.localhost gives you a file of 17 kB|||late.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves late.txt|in ~/downloads
STEPS
# A page that has just come starts a file by itself and closes: nobody clicked in it, and its user waits for that very file.
run saves-shuts-load "$evil/act?window.open('/gives?/slowly?4000,own.txt')" <<STEPS
title ready
click 600 300
title gives
tabs 2
title ready
tabs 1
asks evil.localhost gives you a file of 17 kB|||own.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves own.txt|in ~/downloads
STEPS
# Nobody opened it: its tab stays without a page, and the question in it.
run saves-shuts-alone "$evil/shuts?1,/file?own.txt" <<STEPS
title shuts
click 600 300
asks evil.localhost gives you a file of 17 kB|||own.txt|1|Save/Do not save
title New page
tabs 1
asks evil.localhost gives you a file of 17 kB|||own.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves own.txt|in ~/downloads
STEPS
# What the page before waits for takes no place of the next one's.
run saves-waits-on "$evil/hoards" <<STEPS
title hoards
click 600 300
title asked
notice Four files of this page are waiting already, so Boosty has refused one more.
key 38 12 2
type evil.localhost:$port/page?next,location='/file?other.txt'
key 28 13 0
asks evil.localhost gives you a file of 17 kB|||other.txt|1|Save/Do not save
sleep 600
key 1 27 0
asks
STEPS
# What nobody has clicked for outlives its page too, and there is an end to it: four of the page that is there, and four of all that were there before.
run saves-waits-most "$evil/~saves-waits-most/hoards?alone" <<STEPS
title asked
key 20 20 2
type site9.localhost:$port/~saves-waits-most/waiting
key 28 13 0
title 4 wait
key 2 49 2
title asked
key 38 12 2
type bank.localhost:$port/~saves-waits-most/hoards?alone2
key 28 13 0
title asked 2
key 3 50 2
title 8 wait
key 2 49 2
title asked 2
key 38 12 2
type site1.localhost:$port/~saves-waits-most/hoards?alone3
key 28 13 0
notice The page has gone, and its file with it: its server had not answered yet.
title asked 3
key 3 50 2
sleep 700
title 8 wait
key 2 49 2
title asked 3
key 17 23 2
title 0 wait
STEPS
# A file that no click began and whose server fails has no line, for nobody was asked about it, but a word: at once, or when its tab comes to the front.
alone="a=document.createElement('a');a.download='';a.href="
run saves-fails "$evil/page?alone,$alone'/gone?700';onload=()=>a.click()" <<'STEPS'
title alone
notice A file did not come: its server broke off.
saves
asks
STEPS
run saves-fails-behind "$evil/page?alone,$alone'/gone?3000';onload=()=>a.click()" <<'STEPS'
title alone
key 20 20 2
title New page
sleep 4000
notice!
key 2 49 2
notice A file did not come: its server broke off.
title alone
saves
STEPS
# Also when the page that asked for it closes itself just then: the word goes to the tab that is in front after it.
run saves-fails-shuts "$evil/act?window.open('/gives?/gone?700')" <<'STEPS'
title ready
click 600 300
title gives
notice A file did not come: its server broke off.
title ready
notice A file did not come: its server broke off.
tabs 1
saves
STEPS
# Behind another tab, too: the word that was kept there goes to whoever takes its place.
run saves-fails-shuts-behind "$evil/act?window.open('/page?late,a=document.createElement(%22a%22);a.download=%22%22;a.href=%22/gone?2500%22;onload=()=>a.click();setTimeout(close,5000)')" <<'STEPS'
title ready
click 600 300
title late
key 2 49 2
title ready
notice!
tabs 2
notice A file did not come: its server broke off.
tabs 1
saves
STEPS
# Who opened it has gone by then: the word goes to the tab that its user looks at.
run saves-fails-orphan "$evil/act?window.open('/page?late,a=document.createElement(%22a%22);a.download=%22%22;a.href=%22/gone?4000%22;onload=()=>a.click();setTimeout(close,6500)')" <<'STEPS'
title ready
click 600 300
title late
key 20 20 2
title New page
key 2 49 2
title ready
key 17 23 2
title late
key 3 50 2
title New page
notice!
tabs 2
notice A file did not come: its server broke off.
tabs 1
saves
STEPS
# Whoever only passes by has not read it.
run saves-fails-passing "$evil/page?alone,$alone'/gone?3000';onload=()=>a.click()" <<'STEPS'
title alone
key 20 20 2
title New page
key 20 20 2
sleep 4000
notice!
key 2 49 2
key 3 50 2
sleep 300
notice!
key 2 49 2
title alone
notice A file did not come: its server broke off.
STEPS
# When more than four have lost their page, the page with the most of them gives one up. What a user waits for from the page before stays, whatever the next one has asked for.
run saves-gives-way "$evil/page?first,$alone'/slowly?15000,mine.txt';onload=()=>a.click()" <<STEPS
title first
sleep 700
key 38 12 2
type bank.localhost:$port/hoards?alone2
key 28 13 0
title asked 2
key 38 12 2
type site1.localhost:$port/page?here,0
key 28 13 0
title here
asks evil.localhost gives you a file of 17 kB|||mine.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves mine.txt|in ~/downloads
STEPS
# Four files of the page that is there and four of the one before have all been promised a question, also when every server answers while their tab is behind.
fours="i=0;f=()=>{a=document.createElement('a');a.href='/slowly?9000,'+document.title+(++i)+'.txt';a.download='';a.click();i<4&&setTimeout(f,300)};onload=f"
run saves-eight "$evil/page?first,$fours" < <(printf '%s\n' "title first" "sleep 1600" "key 38 12 2" "type bank.localhost:$port/page?second,$fours" "key 28 13 0" "title second" "sleep 1600" "key 20 20 2" "title New page" "sleep 11000" "notice!" "key 2 49 2" "title second"
    for of in first second; do for i in 1 2 3 4; do printf '%s\n' "asks $([ $of = first ] && echo evil || echo bank).localhost gives you a file of 17 kB|||$of$i.txt|1|Save/Do not save$([ $i = 1 ] || echo '/No more of these')" "key 1 27 0"; done; done; echo asks)
# The ninth has no place, and nobody is sent away for it.
run saves-ninth "$evil/hands?9000:a1.txt,9000:a2.txt,9000:a3.txt,9000:a4.txt|http://bank.localhost:$port/hands?12000;9000:b1.txt,9000:b2.txt,9000:b3.txt,9000:b4.txt|/hands?0:ninth.txt|stay" < <(printf '%s\n' "asks evil.localhost gives you a file of 17 kB|||a1.txt|1|Save/Do not save" \
    "notice Eight files are waiting in this tab, so Boosty has refused one more." "title hands"; for n in a1 a2 a3 a4 b1 b2 b3 b4; do printf '%s\n' "asks $([ ${n%?} = a ] && echo evil || echo bank).localhost gives you a file of 17 kB|||$n.txt|1|Save/Do not save..." "key 1 27 0"; done; echo asks)
# A page that loads itself again and again is one website, and not many pages: it gives up its own, and never what its user waits for from the page before it.
run saves-visits "$evil/page?first,$alone'/slowly?15000,mine.txt';onload=()=>a.click()" <<STEPS
title first
sleep 700
key 38 12 2
type bank.localhost:$port/visits?6
key 28 13 0
title visit 6
asks evil.localhost gives you a file of 17 kB|||mine.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves mine.txt|in ~/downloads
STEPS
# A window has 64 of them at the most, and each page four.
run saves-most-tabs "http://site1.localhost:$port/hoards?alone1" < <(echo "title asked 1"; for i in $(seq 2 17); do printf '%s\n' "key 20 20 2" "type site$i.localhost:$port/hoards?alone$i" "key 28 13 0" "title asked $i"; done
    printf '%s\n' "notice 64 files are waiting in this window, so Boosty has refused one more." "tabs 17")
# What keeps its line open takes nothing from the other tabs: twenty of them, and the next page comes.
run loads-many "http://site1.localhost:$port/hoards?alone1" < <(echo "title asked 1"; for i in 2 3 4 5; do printf '%s\n' "key 20 20 2" "type site$i.localhost:$port/hoards?alone$i" "key 28 13 0" "title asked $i"; done
    printf '%s\n' "key 20 20 2" "type bank.localhost:$port/page?here,0" "key 28 13 0" "title here")
typed() { printf '%s\n' "key 20 20 2" "type $1" "key 28 13 0"; }
# A page may keep a WebSocket to its own server and to another one. The title says how it went.
for how in own other; do [ $how = own ] && to=evil || to=take1
    run sockets-$how "$evil/page?begins,w=new WebSocket('ws://$to.localhost:$port/~sockets-$how/socket');w.onopen=()=>document.title='open';w.onclose=e=>document.title=document.title+' closed '+e.code" <<'STEPS'
title open
sleep 1000
title open
STEPS
done
# A message may be longer than what is read at once. Where the line is a secure one, a part of it may have come and lie with the library that opens it: no
# more comes over the line then, and the message is there all the same: it comes as many small records together, and a browser that takes one each time it is called
# has most of them still to come when nobody calls any more. What a page says has to get out whole too.
for how in large large-sends secure secure-sends; do case $how in large*) at=ws://take1.localhost:$port;; *) at=wss://${known#*//};; esac
    if [ "${how%sends}" = "$how" ]; then run sockets-$how "$evil/page?begins,w=new WebSocket('$at/~sockets-$how/socket?60000');w.onmessage=e=>document.title='got '+e.data.size;w.onclose=()=>document.title+=' closed'" <<<"title got 60000"
    else run sockets-$how "$evil/page?begins,w=new WebSocket('$at/~sockets-$how/socket?takes');w.onopen=()=>w.send(new Uint8Array(1e6));w.onmessage=e=>document.title='took '+e.data;w.onclose=()=>document.title+=' closed'" <<<"title took 1000000"; fi; done
# A WebSocket that has ended gives its place back: a page may open many, one after the other.
run sockets-again "$evil/page?begins,n=0;f=()=>{let w=new WebSocket('ws://take1.localhost:$port/~sockets-again/socket');w.onopen=()=>w.close();w.onclose=()=>{document.title='ended '+ ++n;n<150&&f()}};f()" <<<"title ended 150"
# The line of a WebSocket ends with its page, also when the server doesn't hear that it shall. Else the next page in that tab finds no place for what belongs to it.
here() { printf '%s\n' "key 38 12 2" "type $1" "key 28 13 0"; }
run sockets-leaves "$evil/page?begins,w=new WebSocket('ws://take1.localhost:$port/~sockets-leaves/socket?deaf');w.onopen=()=>document.title='open'" < <(printf '%s\n' "title open" "sh [ \"\$(curl -s 'http://127.0.0.1:$port/~sockets-leaves/waiting?n')\" = 1 ]"; here "bank.localhost:$port/page?here,0"
    printf '%s\n' "title here" "sh for i in \$(seq 40); do now=\$(curl -s 'http://127.0.0.1:$port/~sockets-leaves/waiting?n'); [ \"\$now\" = 0 ] && break; sleep .5; done; echo \"lines: \$now\" >&2; [ \"\$now\" = 0 ]")
# Either side may say goodbye first. The one that hears it says the same back before the line ends, and the page is told the word that came.
run sockets-bye "$evil/page?begins,w=new WebSocket('ws://take1.localhost:$port/~sockets-bye/socket?bye');w.onclose=e=>document.title=['closed',e.code,e.reason,e.wasClean].join(' ')" < <(printf '%s\n' "title closed 4001 bye true" "sh curl -sf -m 5 'http://127.0.0.1:$port/after?echoed' > /dev/null")
# Many servers don't wait for that, and hang up right after their goodbye, or with all that the page has said still unread, so that the line is reset. Their word has come all the same.
run sockets-rude "$evil/page?begins,w=new WebSocket('ws://take1.localhost:$port/~sockets-rude/socket?rude');w.onerror=()=>document.title='error';w.onclose=e=>document.title+=[' closed',e.code,e.reason,e.wasClean].join(' ')" <<<"title begins closed 4001 bye true"
run sockets-ruder "$evil/page?begins,w=new WebSocket('ws://take1.localhost:$port/~sockets-ruder/socket?ruder');w.onopen=()=>w.send(new Uint8Array(16777216));w.onerror=()=>document.title='error';w.onclose=e=>document.title+=[' closed',e.code,e.reason].join(' ')" <<<"title begins closed 4001 bye"
# A server may take its time with the answer. One that never gives it has the line for a while and no longer, though the page stays.
run sockets-late "$evil/page?begins,w=new WebSocket('ws://take1.localhost:$port/~sockets-late/socket?late');w.onopen=()=>w.close(1000);w.onclose=e=>document.title=['closed',e.code,e.wasClean].join(' ')" <<<"title closed 1000 true"
run sockets-unanswered "$evil/page?begins,w=new WebSocket('ws://take1.localhost:$port/~sockets-unanswered/socket?deaf');w.onopen=()=>w.close(1000);w.onclose=e=>document.title=['closed',e.code,e.wasClean].join(' ')" \
    < <(printf '%s\n' "title closed 1006 false" "sleep 1000" "sh [ \"\$(curl -s 'http://127.0.0.1:$port/~sockets-unanswered/waiting?n')\" = 0 ]")
# What a page has said before its goodbye gets out, also when the server takes it so slowly that the goodbye itself waits for longer than such a while.
run sockets-slow "$evil/page?begins,w=new WebSocket('ws://take1.localhost:$port/~sockets-slow/socket?slow');w.onopen=()=>{w.send(new Uint8Array(16777216));w.close(1000)};w.onclose=e=>document.title=['closed',e.code,e.wasClean].join(' ')" \
    < <(printf '%s\n' "title closed 1000 true" "sh curl -sf -m 5 'http://127.0.0.1:$port/after?took' > /dev/null")
# A page that goes while the server takes nothing leaves no line behind, for all that it still had to say. The server doesn't see that, so the browser is asked: a line that is still
# somebody's, and has much that did not go out. Only this run's own browser counts: others go beside it and have such lines too.
unsent() { echo "sh own=\$(pgrep -P \$BROWSER -f '^WebKitNetworkProcess '); [ -n \"\$own\" ] || exit 1; for i in \$(seq $1); do now=\$(ss -Htnp state established 'dport = :$port' | awk '\$2 > 100000' | grep -c \"pid=\$own,\"); [ \"\$now\" = $2 ] && break; sleep .5; done; echo \"unsent: \$now\" >&2; [ \"\$now\" = $2 ]"; }
run sockets-blocked "$evil/page?begins,w=new WebSocket('ws://take1.localhost:$port/~sockets-blocked/socket?dumb');w.onopen=()=>{w.send(new Uint8Array(16777216));document.title='sent'}" < <(echo "title sent"; unsent 10 1; here "bank.localhost:$port/page?here,0"; echo "title here"; unsent 30 0)
# The same where the page had said goodbye to a server that takes its message slowly: while the page is there it may go on for long, and with the page it ends. One goes elsewhere and is kept
# for the way back, where it hears how its WebSocket ended; the other one's tab is closed.
slower="begins,w=new%20WebSocket('ws://take1.localhost:$port/~NAME/socket?slower');w.onopen=()=>{w.send(new%20Uint8Array(33554432));w.close(1000);document.title='sent'};w.onclose=e=>document.title+=['',e.code,e.wasClean].join('%20')"
run sockets-slower-left "$evil/page?${slower/NAME/sockets-slower-left}" < <(echo "title sent"; unsent 10 1; here "bank.localhost:$port/page?here,0"; echo "title here"; unsent 14 0; printf '%s\n' "key 105 0 4" "title sent 1006 false")
run sockets-slower-shut "http://bank.localhost:$port/page?here,0" < <(echo "title here"; typed "evil.localhost:$port/page?${slower/NAME/sockets-slower-shut}"; echo "title sent"; unsent 10 1; printf '%s\n' "key 17 23 2" "title here"; unsent 14 0)
# And one that is taken out of its page, a frame, while the page stays.
run sockets-slower-frame "$evil/page?begins,f=document.body.appendChild(document.createElement('iframe'));w=new%20f.contentWindow.WebSocket('ws://take1.localhost:$port/~sockets-slower-frame/socket?slower');w.onopen=()=>{w.send(new%20Uint8Array(33554432));w.close(1000);document.title='sent'};onclick=()=>{f.remove();document.title='gone'}" \
    < <(echo "title sent"; unsent 10 1; printf '%s\n' "click 600 300" "title gone"; unsent 14 0)
# A WebSocket to a server that is there and takes nobody waits, and the one of another page does not wait with it: curl gives up after half a minute, and then that one would come too.
stuck=127.0.0.1:$(sed -nE 's/^stuck ([0-9]+)$/\1/p' server.out)
run sockets-stuck "$evil/page?waits,w=new WebSocket('ws://$stuck/')" < <(printf '%s\n' "title waits" "sh curl -s -m 1 'http://$stuck/'; [ \$? = 28 ]"
    typed "bank.localhost:$port/page?begins,t=Date.now();w=new%20WebSocket('ws://'+location.host+'/~sockets-stuck/socket');w.onopen=()=>document.title=Date.now()-t%3C5000?'open':'late'"; echo "title open")
# One page asks for more lines than the browser has in all, of servers that never answer: what the user asks for comes all the same. How many lines
# the page holds then is counted where they end, as soon as the number stands still: a browser that gave it a few only would be green for nothing.
lines() { # RUN LEAST MOST: waits for that
    echo "sh was=; for i in \$(seq 40); do now=\$(curl -s 'http://127.0.0.1:$port/~$1/waiting?n'); [ \"\$now\" = \"\$was\" ] && [ \"\$now\" -ge $2 ] && break; was=\$now; sleep .5; done; echo \"$1: \$now lines\" >&2; [ \"\$now\" -ge $2 ] && [ \"\$now\" -le $3 ]"
}
whole="bank.localhost:$port/page?here,fetch('/second.html').then(()=>document.title='whole')" # a page that is there when what belongs to it has come too
for how in page sockets both; do [ $how = page ] && asks=40 || asks=40,$how
    run loads-one-$how "$evil/~loads-one-$how/takes?$asks" < <(echo "title takes 1"; lines loads-one-$how 24 32; typed "$whole"; printf '%s\n' "title whole" "trouble"); done
# A page with frames of five websites has as many that ask, in the one process of their tab, and so they have together what a page has. While the lines are counted the browser does nothing else, so each frame has begun before.
run loads-one-frames "$evil/page?frames,n=0;onmessage=()=>document.title='frames '+ ++n;for(i=1;i%3C6;i++)document.body.append(Object.assign(document.createElement('iframe'),{src:%60//site\${i}.localhost:$port/~loads-one-frames/takes?40%60}))" < <(echo "title frames 5"; lines loads-one-frames 24 32; typed "$whole"; printf '%s\n' "title whole" "trouble")
# Many servers are asked for leave before a page of another website may ask them, and the page that its user goes to has such a question of its own.
run loads-one-asks "$evil/~loads-one-asks/takes?40,asks" < <(echo "title takes 1"; lines loads-one-asks 5 128
    typed "bank.localhost:$port/page?here,fetch('//take41.localhost:$port/shared',{headers:{'x-own':'1'}}).then(()=>document.title='whole')"; printf '%s\n' "title whole" "trouble")
# Two websites in one tab have all that its process may have, and then their user goes to another page there.
run loads-one-left "$evil/page?frames,n=0;onmessage=()=>document.title='frames '+ ++n;for(i=1;i%3C3;i++)document.body.append(Object.assign(document.createElement('iframe'),{src:%60//site\${i}.localhost:$port/~loads-one-left/takes?40,deaf%60}))" < <(echo "title frames 2"; lines loads-one-left 24 32; here "$whole"; printf '%s\n' "title whole" "trouble")
# Four tabs ask for all they can get, and so nothing is left for ordinary loads: what is typed then comes all the same.
run loads-all "http://site1.localhost:$port/~loads-all/takes?40" < <(echo "title takes 1"; for i in 2 3 4; do typed "site$i.localhost:$port/~loads-all/takes?40"; echo "title takes $i"; done; lines loads-all 110 120; typed "bank.localhost:$port/page?here,0"; echo "title here")
# And the workers of three websites ask, each website in a tab of its own, for a worker lives in a process of the website whose tab it is. They belong to no page, and all of them together have what a tab has.
run loads-one-workers "http://site1.localhost:$port/~loads-one-workers/takes?40,worker" < <(echo "title takes 1"; for i in 2 3; do typed "site$i.localhost:$port/~loads-one-workers/takes?40,worker"; echo "title takes $i"; done; lines loads-one-workers 40 48
    typed "$whole"; printf '%s\n' "title whole" "trouble")
# So does what its user asks for in the page itself, a press on it and the same page again.
run loads-one-press "$evil/~loads-one-press/takes?40" < <(echo "title takes 1"; lines loads-one-press 24 32; printf '%s\n' "click 600 300" "title the second page")
run loads-one-again "$evil/~loads-one-again/takes?40" < <(echo "title takes 1"; lines loads-one-again 24 32; printf '%s\n' "key 63 0 0" "title takes 2"; lines loads-one-again 24 32)
# A page holds every line to a server that it can have, and the user wants to go to that server.
run loads-one-server "$evil/~loads-one-server/takes?1" < <(echo "title takes 1"; lines loads-one-server 5 6; typed "take1.localhost:$port/page?here,0"; echo "title here")
# Curl keeps no list of other servers for a website: it would write one for every connection that ends.
run keeps-no-list "$evil/second.html" <<'STEPS'
title the second page
still
STEPS
# Who does not want the file does not get it: the line to its server ends with the answer.
run saves-no "$evil/~saves-no/waiting" <<STEPS
title 0 wait
key 38 12 2
type evil.localhost:$port/~saves-no/holds?no.bin
key 28 13 0
asks evil.localhost gives you a file of 100 kB|||no.bin|1|Save/Do not save
title 1 wait
sleep 600
key 1 27 0
asks
title 0 wait
STEPS
# A tab that holds four files of pages before has no place for the one of a page that it opened: that one keeps its tab.
run saves-shuts-full "$evil/hoards?alone" <<STEPS
title asked
key 38 12 2
type evil.localhost:$port/act?window.open('/shuts?1,/slowly?6000,late.txt')
key 28 13 0
title ready
click 600 300
title shuts
tabs 2
sleep 700
click 600 300
title New page
tabs 2
asks evil.localhost gives you a file of 17 kB|||late.txt|1|Save/Do not save
tabs 2
STEPS
# Four questions about files of its own page take nothing from that place.
run saves-shuts-room "$evil/act?window.open('/shuts?1,/slowly?6000,late.txt');f=i=>{a=document.createElement('a');a.href='/file?'+i+'.txt';a.download='';a.click();i<4&&setTimeout(f,300,i+1)};f(1)" < <(printf '%s\n' "title ready" "click 600 300" "title shuts" "tabs 2" "sleep 3000" "click 600 300" "title ready" "tabs 1"
    for i in 1 2 3 4; do printf '%s\n' "asks evil.localhost gives you a file of 17 kB|||$i.txt|1|Save/Do not save$([ $i = 1 ] || echo '/No more of these')" "key 1 27 0"; done
    printf '%s\n' "asks evil.localhost gives you a file of 17 kB|||late.txt|1|Save/Do not save" "sleep 600" "key 28 13 0" "saves late.txt|in ~/downloads")
# A question about a file whose page has gone counts like one of the page that is there: the second one can be silenced.
run saves-counts-late "$evil/act?['one','two'].forEach((n,i)=>setTimeout(()=>{a=document.createElement('a');a.href='/slowly?4000,'+n+'.txt';a.download='';a.click()},i*200));setTimeout(()=>{location='/second.html'},1500)" <<'STEPS'
title ready
click 600 300
title the second page
asks evil.localhost gives you a file of 17 kB|||one.txt|1|Save/Do not save
key 1 27 0
asks evil.localhost gives you a file of 17 kB|||two.txt|1|Save/Do not save/No more of these
key 1 27 0
asks
STEPS
# Who wants no more files of the page before gets none, and is told so once one comes; the page that is there may ask as before.
later="['one,4000','two,4200','three,9000'].forEach((w,i)=>setTimeout(()=>{[n,t]=w.split(',');a=document.createElement('a');a.href='/slowly?'+t+','+n+'.txt';a.download='';a.click()},i*200))"
run saves-silence "$evil/act?$later;setTimeout(()=>{location=%22/act?document.title=confirm('Sure')%22},1500)" <<STEPS
title ready
click 600 300
asks evil.localhost gives you a file of 17 kB|||one.txt|1|Save/Do not save
key 1 27 0
asks evil.localhost gives you a file of 17 kB|||two.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 2
asks
click 600 300
asks evil.localhost says|Sure|...
sleep 600
key 28 13 0
title true
notice You wanted no more files from there, so this one is not saved.
asks
saves
key 38 12 2
type evil.localhost:$port/hands?3000:four.txt
key 28 13 0
title the second page
asks evil.localhost gives you a file of 17 kB|||four.txt|1|Save/Do not save
key 1 27 0
asks
STEPS
# It falls on the files of whoever it was said of, and on nobody else's.
run saves-silence-others "http://bank.localhost:$port/hands?14000:export.txt|$evil/hands?3000:one.txt,3200:two.txt,8000:three.txt" <<'STEPS'
title the second page
asks evil.localhost gives you a file of 17 kB|||one.txt|1|Save/Do not save
key 1 27 0
asks evil.localhost gives you a file of 17 kB|||two.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 2
asks
notice You wanted no more files from there, so this one is not saved.
asks bank.localhost gives you a file of 17 kB|||export.txt|1|Save/Do not save...
sleep 600
key 28 13 0
saves export.txt|in ~/downloads
STEPS
# A question that stands stays when its page goes on, whatever was said of the files of the page before that one.
run saves-silence-stands "$evil/hands?3000:one.txt,3200:two.txt,30000:three.txt" <<STEPS
title the second page
asks evil.localhost gives you a file of 17 kB|||one.txt|1|Save/Do not save
key 1 27 0
asks evil.localhost gives you a file of 17 kB|||two.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 2
asks
key 38 12 2
type site1.localhost:$port/hands?5000;0:invoice.txt
key 28 13 0
title hands
asks site1.localhost gives you a file of 17 kB|||invoice.txt|1|Save/Do not save
title the second page
sleep 600
asks site1.localhost gives you a file of 17 kB|||invoice.txt|1|Save/Do not save...
sleep 600
key 28 13 0
saves invoice.txt|in ~/downloads
STEPS
# And it goes along with them to the tab that takes them in.
run saves-silence-moves "$evil/act?window.open('/hands?3000:one.txt,3200:two.txt,12000:three.txt|/closes?8000')" <<'STEPS'
title ready
click 600 300
title closes
asks evil.localhost gives you a file of 17 kB|||one.txt|1|Save/Do not save
key 1 27 0
asks evil.localhost gives you a file of 17 kB|||two.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 2
asks
title ready
tabs 1
notice You wanted no more files from there, so this one is not saved.
asks
saves
STEPS
# And who wants no more of the page that is there still gets what they wait for from the one before.
run saves-silence-page "$evil/act?a=document.createElement('a');a.href='/slowly?9000,mine.txt';a.download='';a.click();setTimeout(()=>{location=%22/act?for(i=0;i%3C3;%2B%2Bi)confirm('Sure');document.title='done'%22},1500)" <<'STEPS'
title ready
click 600 300
sleep 4000
title ready
click 600 300
asks evil.localhost says|Sure|...
key 1 27 0
asks evil.localhost says|Sure|...
sleep 600
key 28 13 2
title done
asks evil.localhost gives you a file of 17 kB|||mine.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves mine.txt|in ~/downloads
STEPS
# A page that closes itself leaves them to the one that opened it, and they end with that one.
run saves-shuts-stays "$evil/act?window.open('/~saves-shuts-stays/hoards?shuts')" <<STEPS
title ready
click 600 300
title asked
tabs 2
key 20 20 2
type evil.localhost:$port/~saves-shuts-stays/waiting
key 28 13 0
title 4 wait
sleep 6000
tabs 2
title 4 wait
key 2 49 2
title ready
key 17 23 2
title 0 wait
STEPS
# A body in chunks has no length beforehand and a mark at its end: without the mark it is not whole. A length that stands beside them counts for nothing.
run saves-chunked "$evil/page?chunks,l=['whole.txt','part.txt,cut','more.txt,17001'];onclick=()=>{location='/chunked?'+l.shift()}" <<'STEPS'
title chunks
click 600 300
asks evil.localhost gives you a file|||whole.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves whole.txt|in ~/downloads
click 600 300
asks evil.localhost gives you a file|||part.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves whole.txt|in ~/downloads/part.txt|Not saved: it broke off
click 600 300
asks evil.localhost gives you a file|||more.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves whole.txt|in ~/downloads/part.txt|Not saved: it broke off/more.txt|in ~/downloads
STEPS
# Over https too, where the end of the line alone may be the end of a body that has neither chunks nor a length. It trusts the server as saves-secure does.
run saves-chunked-secure "$known/page?chunks,l=['whole.txt','part.txt,cut'];onclick=()=>{location='/chunked?'+l.shift()}" <<'STEPS'
title chunks
click 600 300
asks known.localhost gives you a file|||whole.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves whole.txt|in ~/downloads
click 600 300
asks known.localhost gives you a file|||part.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves whole.txt|in ~/downloads/part.txt|Not saved: it broke off
STEPS
# A body without a length and without chunks ends with its line. One that the server has reset is no end.
run saves-open "$evil/page?open,l=['whole.txt','part.txt,reset'];onclick=()=>{location='/open?'+l.shift()}" <<'STEPS'
title open
click 600 300
asks evil.localhost gives you a file|||whole.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves whole.txt|in ~/downloads
click 600 300
asks evil.localhost gives you a file|||part.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves whole.txt|in ~/downloads/part.txt|Not saved: it broke off
STEPS
# Where the line is a secure one, a server may leave without its last word, and the file is whole. The name has two addresses here and nobody answers at the first: what went wrong there says nothing of the file.
run saves-secure "$known/page?open,l=['whole.txt','part.txt,reset','harm.txt,harm'];onclick=()=>{location='/open?'+l.shift()}" <<'STEPS'
title open
click 600 300
asks known.localhost gives you a file|||whole.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves whole.txt|in ~/downloads
click 600 300
asks known.localhost gives you a file|||part.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves whole.txt|in ~/downloads/part.txt|Not saved: it broke off
click 600 300
asks known.localhost gives you a file|||harm.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves whole.txt|in ~/downloads/part.txt|Not saved: it broke off/harm.txt|Not saved: it broke off
STEPS
case " ${ONLY:-saves-secure} " in *" saves-secure "*|*" saves-chunked-secure "*|*" sockets-secure"*) cat "$roots" "$(sed -nE 's/^known [0-9]+ (.*)$/\1/p' server.out)" > roots.crt;; esac
# Packed for the way: the length is that of the package, and what lies there is what was in it.
run saves-packed "$evil/packed?words.txt" <<'STEPS'
asks evil.localhost gives you a file|||words.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves words.txt|in ~/downloads
STEPS
# A website's own worker makes a file and says a length that is not true: no server and no line has checked it.
run saves-worker "$evil/makes?17001" <<'STEPS'
title makes files
click 600 300
asks evil.localhost gives you a file|||made.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves made.txt|in ~/downloads
STEPS
# The server was asked ahead of the worker and has something else under that name: what lies there is what the worker made.
run saves-worker-ahead "$evil/makes?17000,17000,ahead" <<'STEPS'
title makes files
click 600 300
asks evil.localhost gives you a file|||made.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves made.txt|in ~/downloads
sh [ "$(tr -d w < "$HOME/downloads/made.txt" | wc -c)" = 0 ] && [ "$(wc -c < "$HOME/downloads/made.txt")" = 17000 ]
STEPS
# The same where the worker does not wait for what the server was asked ahead, and the server still owes it when the question comes.
run saves-worker-first "$evil/makes?17000,17000,first" <<STEPS
title makes files
click 600 300
asks evil.localhost gives you a file|||made.txt|1|Save/Do not save
sh curl -sf -m 5 '127.0.0.1:$port/after?ahead' > /dev/null
sh curl -sf '127.0.0.1:$port/now?first' > /dev/null
sleep 600
key 28 13 0
saves made.txt|in ~/downloads
sh [ "\$(tr -d w < "\$HOME/downloads/made.txt" | wc -c)" = 0 ] && [ "\$(wc -c < "\$HOME/downloads/made.txt")" = 17000 ]
STEPS
# What a worker still says about a file that its user has ended, or that had no room, is late and no more: its page goes on.
run saves-worker-cross "$evil/makes?1000000000,1000000000,flows" < <(printf '%s\n' "title makes files" "process makes"; for i in 1 2 3; do
    printf '%s\n' "click 600 300" "asks evil.localhost gives you a file|||made.txt|1|Save/Do not save$([ $i = 1 ] || echo '/No more of these')" "sleep 600" "key 28 13 0" "sleep 1500" "click 545 617" "saves" "sleep 1500" "title makes files" "trouble" "same makes"; done)
run saves-short-worker-middle "$evil/makes?100000000,100000000,after:middle" < <(printf '%s\n' "title makes files" "process makes" "click 600 300" "asks evil.localhost gives you a file|||made.txt|1|Save/Do not save" "sleep 600" "key 28 13 0" "saves made.txt|1 kB so far" "sh curl -sf '127.0.0.1:$port/now?middle' > /dev/null" "saves made.txt|Not saved: it broke off" "sleep 2000" "trouble" "same makes" \
    "click 600 300" "asks evil.localhost gives you a file|||made.txt|1|Save/Do not save/No more of these" "key 1 27 0" "asks")
# A website may give up its worker, which ends at once when the last page has gone.
gives_up() { printf '%s\n' "key 38 12 2" "type evil.localhost:$port/page?begins,navigator.serviceWorker.getRegistration('/').then(r=>r.unregister()).then(done=>document.title='given%20up%20'+done)" "key 28 13 0" "title given up true"; here "bank.localhost:$port/page?here,0"; echo "title here"; }
file="evil.localhost gives you a file|||made.txt|1|Save/Do not save"
# A page that is kept for the way back has left its worker alone with the file. Neither takes the other along.
run saves-worker-kept "$evil/makes?17000,17000,never" < <(printf '%s\n' "title makes files" "process makes" "click 600 300" "asks $file" "sleep 600" "key 28 13 0" "sleep 1500"; here "bank.localhost:$port/page?here,0"; printf '%s\n' "title here" "sleep 15000" \
    "saves made.txt|13 kB so far" "click 545 617" "saves" "key 105 0 4" "title makes files" "same makes")
# A worker that ends while another page of its website stays, so that nothing ends with the line to its process.
for how in saves-worker-ends saves-worker-asked-ends; do run $how "$evil/makes?17000,17000,never" < <(printf '%s\n' "title makes files" "key 20 20 2" "type other.evil.localhost:$port/page?beside,0" "key 28 13 0" "title beside" "key 2 49 2" "title makes files" "click 600 300" "asks $file"
    [ $how = saves-worker-asked-ends ] || printf '%s\n' "sleep 600" "key 28 13 0" "sleep 1500"; gives_up; echo "sleep 3000"
    [ $how = saves-worker-ends ] || printf '%s\n' "asks $file" "key 28 13 0"; echo "saves made.txt|Not saved: it broke off"); done
# A worker that goes before its file is whole takes the rest with it, and the line says so: when its website gives it up, and when its process ends. Nobody takes the part that is there for the whole.
run saves-worker-left "$evil/makes?17000,17000,beats:left" < <(printf '%s\n' "title makes files" "click 600 300" "asks $file" "sleep 600" "key 28 13 0" "saves made.txt|13 kB so far"; gives_up
    printf '%s\n' "saves made.txt|Not saved: it broke off" "sleep 6000" "sh [ \"\$(curl -s 'http://127.0.0.1:$port/since?left')\" -ge 4 ]")
run saves-worker-killed "$evil/makes?17000,17000,never" < <(printf '%s\n' "title makes files" "click 600 300" "asks $file" "sleep 600" "key 28 13 0" "sleep 1500" "sh kill -9 \$PAGE" "saves made.txt|Not saved: it broke off")
# It goes while its user still thinks about the file: the question stands, and the answer to it says what became of it. Nothing is made for it any more.
for how in saves-worker-asked saves-worker-asked-left; do run $how "$evil/makes?17000,17000,never" < <(printf '%s\n' "title makes files" "click 600 300" "asks $file"
    if [ $how = saves-worker-asked ]; then echo "sh kill -9 \$PAGE"; else gives_up; fi; printf '%s\n' "sleep 15000" "asks $file" "key 28 13 0" "saves made.txt|Not saved: it broke off"); done
# One that it got from another website: who gives it is whoever was asked for it.
run saves-lent "$evil/makes?0,0,$bank/keeps?lent.txt" <<'STEPS'
title makes files
click 600 300
asks evil.localhost gives you a file|||lent.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves lent.txt|in ~/downloads
STEPS
# An answer that is there already does for a page, and a file is fetched: once its server has said that nothing has changed, and once at the end of a way that was kept too.
run saves-stored "$evil/page?stores,u='/keeps?kept.txt';fetch(u).then(r=>r.blob()).then(()=>{document.title='stored'});onclick=()=>{location=u}" <<'STEPS'
title stored
sleep 500
click 600 300
asks evil.localhost gives you a file of 17 kB|||kept.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves kept.txt|in ~/downloads
STEPS
run saves-stored-led "$evil/page?stores,u='/led?kept.txt';fetch(u).then(r=>r.blob()).then(()=>{document.title='stored'});onclick=()=>{location=u}" <<'STEPS'
title stored
sleep 500
click 600 300
asks evil.localhost gives you a file of 17 kB|||kept.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves kept.txt|in ~/downloads
STEPS
# A file that lies in its own address.
run saves-data "$evil/act?a=document.createElement('a');a.href='data:text/plain,'+'x'.repeat(17000);a.download='made.txt';a.click()" <<'STEPS'
title ready
click 600 300
asks Something in a page of evil.localhost gives you a file of 17 kB|||made.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves made.txt|in ~/downloads
STEPS
run saves-cut "$evil/files" <<'STEPS'
title files
click 100 235
asks evil.localhost gives you a file of 100 kB|||cut.bin|1|Save/Do not save
sleep 600
key 28 13 0
saves cut.bin|Not saved: it broke off
click 100 195
asks evil.localhost gives you a file of 10.0 MB|||slow.bin|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves cut.bin|Not saved: it broke off/slow.bin|2.0 MB of 10.0 MB
still
shot saves-cut.png
sleep 600
click 545 617
saves cut.bin|Not saved: it broke off
sleep 600
click 545 617
saves
still
whole
STEPS
# A new line pushes the others up, and its cross comes to lie where another one was: whoever aimed at that one ends nothing.
run saves-cross "$evil/files" <<'STEPS'
title files
click 100 235
asks evil.localhost gives you a file of 100 kB|||cut.bin|1|Save/Do not save
sleep 600
key 28 13 0
saves cut.bin|Not saved: it broke off
click 100 195
asks evil.localhost gives you a file of 10.0 MB|||slow.bin|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves cut.bin|Not saved: it broke off/slow.bin|...
click! 545 617
sleep 300
saves cut.bin|Not saved: it broke off/slow.bin|2.0 MB of 10.0 MB
sleep 500
click 545 617
saves cut.bin|Not saved: it broke off
STEPS
# The new line is there and not painted yet: a press goes to what its user sees, and where that is no longer so it ends nothing. Once it has been seen it does.
run saves-cross-unpainted "$evil/files" <<'STEPS'
title files
click 100 235
asks evil.localhost gives you a file of 100 kB|||cut.bin|1|Save/Do not save
sleep 600
key 28 13 0
saves cut.bin|Not saved: it broke off
click 100 195
asks evil.localhost gives you a file of 10.0 MB|||slow.bin|1|Save/Do not save/No more of these
still
sleep 600
picture 0
key 28 13 0
sleep 700
click! 545 617
sleep 100
picture 1
saves cut.bin|Not saved: it broke off/slow.bin|2.0 MB of 10.0 MB
sleep 700
click 545 617
saves cut.bin|Not saved: it broke off
STEPS
# A cross under the browser's own list is not seen: its half second begins when the list has gone.
run saves-cross-list "$evil/files" <<'STEPS'
title files
click 100 195
asks evil.localhost gives you a file of 10.0 MB|||slow.bin|1|Save/Do not save
sleep 600
key 28 13 0
saves slow.bin|2.0 MB of 10.0 MB
sleep 700
right 500 540
list 1|0|...
still
sleep 700
key 1 27 0
list
click! 545 617
sleep 300
saves slow.bin|2.0 MB of 10.0 MB
sleep 700
click 545 617
saves
STEPS
# A box whose buttons change under the hand of its user begins its half second anew.
run saves-anew "$evil/hands?4000;0:one.txt,300:two.txt" <<'STEPS'
title hands
asks evil.localhost gives you a file of 17 kB|||one.txt|1|Save/Do not save
key 1 27 0
asks evil.localhost gives you a file of 17 kB|||two.txt|1|Save/Do not save/No more of these
sees evil.localhost gives you a file of 17 kB|||two.txt|1|Save/Do not save
key 28 13 0
sleep 100
saves
asks evil.localhost gives you a file of 17 kB|||two.txt|1|Save/Do not save
key 28 13 0
saves two.txt|in ~/downloads
STEPS
# A cross under a box has not been seen. Who presses a button twice, and the box goes with the first, ends nothing that lay there.
run saves-cross-under "$evil/act?n=(window.n||0)+1;if(n==1){location='/slowfile'}else{document.title='asked%20'+prompt('Long%20'.repeat(90),'Cat')}" <<'STEPS'
size 472 330
title ready
click 200 200
asks evil.localhost gives you a file of 10.0 MB|||slow.bin|1|Save/Do not save
sleep 600
key 28 13 0
saves slow.bin|2.0 MB of 10.0 MB
click 200 100
asks evil.localhost says|Long ...
key 1 27 0
title asked null
still
sleep 700
click 200 100
asks evil.localhost says|Long ...
still
shot saves-cross-under.png
sleep 700
click 440 306 2
asks
sleep 300
saves slow.bin|2.0 MB of 10.0 MB
sleep 700
click 440 306
saves
STEPS
# The process that writes a file ends in the middle of it: the browser says so and clears away what lies there.
run saves-dead "$evil/files" <<'STEPS'
title files
click 100 195
asks evil.localhost gives you a file of 10.0 MB|||slow.bin|1|Save/Do not save
sleep 600
key 28 13 0
saves slow.bin|2.0 MB of 10.0 MB
sh [ -n "$(find "$HOME" -name 'file-*')" ]
sh pkill -KILL -P $BROWSER -f '^WebKitNetworkProcess '
saves slow.bin|Not saved: it broke off
sh [ -z "$(find "$HOME" -name 'file-*')" ]
STEPS
# The next file comes all the same: the page's process finds the new process of the network when it asks for it, and not before.
run saves-after-dead "$evil/page?dead,a=document.createElement('a');a.download='';a.href='/file?beside.txt';onclick=()=>a.click()" <<'STEPS'
title dead
sh pkill -KILL -P $BROWSER -f '^WebKitNetworkProcess '
sleep 1500
click 600 300
asks evil.localhost gives you a file of 17 kB|||beside.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves beside.txt|in ~/downloads
title dead
STEPS
# Closing the window ends it too, and that is said once.
run saves-close "$evil/files" <<'STEPS'
title files
click 100 195
asks evil.localhost gives you a file of 10.0 MB|||slow.bin|1|Save/Do not save
sleep 600
key 28 13 0
saves slow.bin|2.0 MB of 10.0 MB
close?
notice A file is still on its way. Close once more, and it ends too.
title files
sleep 600
click 545 617
saves
click 100 195
asks evil.localhost gives you a file of 10.0 MB|||slow.bin|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves slow.bin|2.0 MB of 10.0 MB
key 17 23 2
notice A file is still on its way. Close once more, and it ends too.
title New page
tabs 1
saves slow.bin|2.0 MB of 10.0 MB
STEPS
# A page that wants more and more is asked to be quiet, and five files are more than there are lines.
run saves-most "$evil/many" < <(echo "title many"; echo "click 600 300"; echo "title asked"; for i in 1 2 3; do printf '%s\n' "asks evil.localhost gives you a file of 1 byte|||f$i|..." "sleep 600" "key 28 13 0"; done
    printf '%s\n' "asks evil.localhost gives you a file of 1 byte|||f4|1|Save/Do not save/No more of these" "sleep 600" "key 28 13 0" "asks" "saves f1|in ~/downloads/f2|in ~/downloads/f3|in ~/downloads/f4|in ~/downloads" "click 600 300" \
        "asks evil.localhost gives you a file of 1 byte|||f1|1|Save/Do not save/No more of these" "sleep 600" "key 28 13 0" "saves f2|in ~/downloads/f3|in ~/downloads/f4|in ~/downloads/f1 (2)|in ~/downloads")
# Another file system: the file is copied, and what a browser before this one has left of a copy goes; what was written to just now may be another one's that has no lock, and stays, as does what only looks like one. A home without the right to write there says so.
run saves-far "$evil/file?far.txt" <<'STEPS'
sh echo grows > "$HOME/downloads/.boosty-456"
asks evil.localhost gives you a file of 17 kB|||far.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves far.txt|in ~/downloads
sh cd "$HOME/downloads" && [ ! -e .boosty-123 ] && [ -f .boosty-456 ] && [ -f .boosty-notes ] && [ -L .boosty-7 ] && rm .boosty-456 .boosty-notes .boosty-7
STEPS
# A copy that another browser is still writing is held by it, and stays.
run saves-far-held "$evil/file?far.txt" <<'STEPS'
sh echo half > "$HOME/downloads/.boosty-9"; touch -d "1 hour ago" "$HOME/downloads/.boosty-9"; flock "$HOME/downloads/.boosty-9" sleep 60 > flock.words 2>&1 < /dev/null &
asks evil.localhost gives you a file of 17 kB|||far.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves far.txt|in ~/downloads
sh [ "$(cat "$HOME/downloads/.boosty-9")" = half ] && rm "$HOME/downloads/.boosty-9"
STEPS
held=$(mktemp -d /dev/shm/held.XXXXXX); mkdir -p home-saves-far-held; ln -s "$held" home-saves-far-held/downloads
far=$(mktemp -d /dev/shm/far.XXXXXX); mkdir -p home-saves-far; ln -s "$far" home-saves-far/downloads; echo left > "$far/.boosty-123"; touch -d "1 hour ago" "$far/.boosty-123"; echo mine > "$far/.boosty-notes"; ln -s .boosty-notes "$far/.boosty-7"
# The network's process may write 65,537 kB into a file and no more (one() above): the last byte finds no place, and what is not whole is not there.
run saves-short "$evil/large?67109889" <<'STEPS'
asks evil.localhost gives you a file of 67.1 MB|||large.bin|1|Save/Do not save
sleep 600
key 28 13 0
saves large.bin|Not saved: it broke off
STEPS
run saves-short-made "$evil/act?b=new Blob([new Uint8Array(1048576)]);a=document.createElement('a');a.href=URL.createObjectURL(new Blob([...Array(64).fill(b),new Blob([new Uint8Array(1025)])]));a.download='made.bin';a.click()" <<'STEPS'
title ready
click 600 300
asks evil.localhost gives you a file of 67.1 MB|||made.bin|1|Save/Do not save
sleep 600
key 28 13 0
saves made.bin|Not saved: it broke off
STEPS
# A disk that is really full: this home has 24 MB.
run saves-full "$evil/large?60000000" <<'STEPS'
asks evil.localhost gives you a file of 60.0 MB|||large.bin|1|Save/Do not save
sleep 600
key 28 13 0
saves large.bin|Not saved: there was no room for it
STEPS
case " ${ONLY:-saves-full} " in *" saves-full "*) mkdir -p home-saves-full; sudo -n mount -t tmpfs -o "size=24m,mode=700,uid=$(id -u)" none home-saves-full || say 1 "saves-full has no small home";; esac
# What a worker has sent before its user answers comes as one piece, and the limit would meet the memory that carries it: so the most of it comes later.
run saves-short-worker "$evil/makes?67109889,67109889,after:short" <<STEPS
title makes files
click 600 300
asks evil.localhost gives you a file|||made.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves made.txt|1 kB so far
sh curl -sf '127.0.0.1:$port/now?short' > /dev/null
saves made.txt|Not saved: it broke off
STEPS
# A worker that has given all of a large file before its user answers, or is made to wait with it: the file is whole, and no process holds it in its memory meanwhile. Here one message
# between two processes carries what it likes; on Thylacine it has 128 MB at most, so a file that is kept and then sent in one piece breaks off there and not here.
run saves-worker-large "$evil/makes?150000000,150000000,tells:large" <<STEPS
title makes files
click 600 300
asks evil.localhost gives you a file|||made.txt|1|Save/Do not save
sh curl -s -m 5 '127.0.0.1:$port/after?large' > /dev/null; true
sleep 600
key 28 13 0
saves made.txt|in ~/downloads
STEPS
# The most that any process of the browser holds now, or has held: under 400 MB.
holds() { echo "sh all=\$(pgrep -P \$BROWSER -f '^WebKit(Web|Network)Process'); most=0; for p in \$all; do kb=\$(sed -nE 's/^$1:[^0-9]*([0-9]+) kB/\\1/p' /proc/\$p/status); echo \"$1 \$kb \$(cut -d ' ' -f 1 /proc/\$p/comm | cut -c1-15) \$p:\$(sed -nE 's/^(Rss[A-Za-z]+):[^0-9]*([0-9]+) kB/ \\1 \\2/p' /proc/\$p/status | tr -d '\\n')\" >&2; [ \"\$kb\" -gt \$most ] && most=\$kb; done; [ \$most -gt 20000 ] && [ \$most -lt 400000 ]"; }
# Where it lies, for six seconds: what each of them has of its own, in MB. What the network's process gives away comes to lie in the page's.
moves() { echo "sh for i in 1 2 3 4 5 6; do echo \"own MB after \$i:\$(for p in \$(pgrep -P \$BROWSER -f '^WebKit(Web|Network)Process'); do tr '\\0' ' ' < /proc/\$p/cmdline | cut -d ' ' -f 1 | tr '\\n' ' '; sed -nE 's/^RssAnon:[^0-9]*([0-9]+)[0-9]{3} kB/\\1/p' /proc/\$p/status; done | tr '\\n' ' ')\" >&2; sleep 1; done; true"; }
# A worker that only passes on what it asked its server for is the usual one. While its user thinks, the file waits with the server.
run saves-worker-passes "$evil/makes?0,0,/heavy?600000000" < <(printf '%s\n' "title makes files" "click 600 300" "asks evil.localhost gives you a file|||heavy.txt|1|Save/Do not save" "sh curl -s -m 15 -o /dev/null -w 'the server has given all: %{http_code} after %{time_total} s (000: not yet)\n' '127.0.0.1:$port/after?heavy600000000' >&2; true"; moves; holds VmHWM; printf '%s\n' "key 1 27 0" "asks" "title makes files")
# A page that asks for much and then takes nothing of it leaves it with the server too: the network's process belongs to all tabs.
run loads-piles "$evil/page?begins,fetch('/heavy?600000001').then(()=>{document.title='busy';setTimeout(()=>{const end=Date.now()+25000;while(Date.now()%3Cend);},300)})" < <(printf '%s\n' "title busy" "sh curl -s -m 12 -o /dev/null -w 'the server has given all: %{http_code} after %{time_total} s (000: not yet)\n' '127.0.0.1:$port/after?heavy600000001' >&2; true"; moves; holds VmHWM)
# And a page that takes what comes does not wait longer for it: this says how long (it is no test of a limit, machines differ).
run loads-quick "$evil/page?begins,(async()=>{document.title='ready';await fetch('/after?loads-quick');let n=0;for(const one=(await fetch('/heavy?600000003')).body.getReader();;){const {done,value}=await one.read();if(done)break;n+=value.length}document.title='after '+n})()" \
    < <(printf '%s\n' "title ready" "sh curl -s '127.0.0.1:$port/now?loads-quick' > /dev/null; date +%s%N > loads-quick.at" "title after 600000003" "sh echo \"600 MB from the network, in bytes: \$(((\$(date +%s%N) - \$(cat loads-quick.at)) / 1000000)) ms\" >&2")
# The same where no server makes it but the page's own worker, and the page is busy.
run loads-served-piles "$evil/page?begins,(async()=>{await navigator.serviceWorker.register('/makes.js?1000000000,1000000000,tells:served-piles');await navigator.serviceWorker.ready;while(!navigator.serviceWorker.controller)await new Promise(r=>setTimeout(r,50));await fetch('/made');document.title='busy';setTimeout(()=>{const end=Date.now()+12000;while(Date.now()%3Cend);},300)})()" < <(echo "title busy"; moves; echo "sh grep ^Shmem: /proc/meminfo >&2"; holds VmHWM)
# What the page's own worker gives it is whole and in order: in one piece that goes in many, in many small ones, and passed on from the server while the page is busy.
served() { echo "$evil/page?begins,(async()=>{await navigator.serviceWorker.register('/makes.js?$1');await navigator.serviceWorker.ready;while(!navigator.serviceWorker.controller)await new Promise(r=>setTimeout(r,50));$2})()"; } # QUERY CODE
run loads-served-whole "$(served 100000017,100000017,whole "const b=await(await fetch('/made')).arrayBuffer();document.title=['after',b.byteLength,new Uint8Array(b).every(x=>x===119)].join(' ')")" < <(echo "title after 100000017 true")
run loads-served-fine "$(served 20000000,20000000,fine "document.title='ready';await fetch('/after?served-fine');const b=await(await fetch('/made')).arrayBuffer();document.title='after '+b.byteLength")" \
    < <(printf '%s\n' "title ready" "sh curl -s '127.0.0.1:$port/now?served-fine' > /dev/null; date +%s%N > served-fine.at" "title after 20000000" "sh echo \"20,000 pieces of a thousand bytes: \$(((\$(date +%s%N) - \$(cat served-fine.at)) / 1000000)) ms\" >&2")
# Wherever an answer ends, just before, at or behind the place where a group of its pieces is full, all of it comes and its end too.
run loads-served-edges "$(served 0,0,edges "let n=0;for(const [part,...sizes] of [[1000,1000,8000,64000,512000],[4096,262144],[16384,262144,2097152,8388608],[1048576,1048576,8388608]])for(const size of sizes)for(const more of [-1,0,1,part-1,part,part+1]){document.title=['at',part,size+more].join(' ');const b=new Uint8Array(await(await fetch('/made?'+(size+more)+','+part)).arrayBuffer());if(b.length!==size+more||!b.every((x,i)=>x===i%25251))throw document.title='wrong '+document.title;++n}document.title='after '+n")" < <(echo "title after 60")
# Large pieces do not overtake the small ones before them.
run loads-served-mixed "$(served 0,0,edges "const b=new Uint8Array(await(await fetch('/made?6000000,1000,1000,300000,1000,1000000')).arrayBuffer());document.title=['after',b.length,b.every((x,i)=>x===i%25251)].join(' ')")" < <(echo "title after 6000000 true")
# Small pieces may go together, but none waits for one that does not come: the worker gives four, and leaves its stream open until the page has read them all.
# The page rests after its first read, be that one piece or two, so that the others are there before it asks for them. (loads-open-ends has an end behind them: where that one is red too, it is not the rest.)
reads() { echo "let n=0,rest=500;const one=(await fetch('$1')).body.getReader(${3:+{mode:'byob'\}}),next=()=>one.read(${3:+new Uint8Array($3)});while(n%3C4000){n+=(await next()).value.length;document.title='has '+n;await new Promise(r=>setTimeout(r,rest));rest=0}await fetch('/now?$2');const {done}=await next();document.title=['after',n,done].join(' ')"; } # URL NAME [BYTES: the page reads into places of its own of so many]
run loads-served-short "$(served 0,0,short:served-short "$(reads /made served-short)")" < <(echo "title after 4000 true")
# The same from a server that gives four pieces and does not end its answer.
run loads-open "$evil/page?begins,(async()=>{$(reads /opens?open open)})()" < <(echo "title after 4000 true")
run loads-open-ends "$evil/page?begins,(async()=>{await fetch('/now?open-ends');$(reads /opens?open-ends open-ends)})()" < <(echo "title after 4000 true")
# And so it does for a page that reads into places of its own, smaller than a piece and larger than all four.
for bytes in 300 9000; do
    run loads-open-into-$bytes "$evil/page?begins,(async()=>{$(reads /opens?into-$bytes into-$bytes $bytes)})()" < <(echo "title after 4000 true")
    run loads-open-into-$bytes-ends "$evil/page?begins,(async()=>{await fetch('/now?ends-$bytes');$(reads /opens?ends-$bytes ends-$bytes $bytes)})()" < <(echo "title after 4000 true")
done
# A page that gives an answer up while it takes what has waited for it, or just before, does so twelve times from one server and gets what it asks for then.
run loads-open-cancels "$evil/page?begins,(async()=>{let n=0;for(let i=0;i%3C12;i++){const one=(await fetch('/opens?cancels'+i)).body.getReader();await one.read();await new Promise(r=>setTimeout(r,300));const last=i%252?one.read():0;await one.cancel();await last;const {done}=await one.read();if(done)document.title='gave up '+ ++n}document.title=['after',n,(await(await fetch('/second.html')).text()).length>0].join(' ')})()" < <(echo "title after 12 true")
run loads-served-passes "$(served 0,0,/counts?50000000 "const a=await fetch('/made');document.title='busy';const end=Date.now()+2000;while(Date.now()%3Cend);let at=0,right=true;for(const one=a.body.getReader();;){const {done,value}=await one.read();if(done)break;for(let i=0;i%3Cvalue.length;i+=Math.min(4093,value.length-1-i)||1)if(value[i]!==(at+i)%25251)right=false;at+=value.length}document.title=['drained',at,right].join(' ')")" < <(echo "title drained 50000000 true")
# A worker that breaks off says so to the page, and one whose page doesn't want it any more hears of that.
run loads-served-breaks "$(served 40000000,40000000,breaks "try{document.title='whole '+(await(await fetch('/made')).arrayBuffer()).byteLength}catch(e){document.title='broken off'}")" < <(echo "title broken off")
run loads-served-gone "$(served 1000000000,1000000000,gone:served-gone "const c=new AbortController;await fetch('/made',{signal:c.signal});document.title='busy';setTimeout(()=>{const end=Date.now()+3000;while(Date.now()%3Cend);c.abort();document.title='given up'},300)")" \
    < <(printf '%s\n' "title busy" "title given up" "sh curl -sf -m 20 '127.0.0.1:$port/after?served-gone' > /dev/null")
# A new version of the worker takes the place of the old one, whose last answer has gone out whole by then to a busy page: that page gets all of it. The worker lives in the first tab's process and the page that waits in the second's.
replaced() { served "$1,$1,$2" "document.title='first';new BroadcastChannel('over').onmessage=()=>setTimeout(()=>{navigator.serviceWorker.oncontrollerchange=()=>document.title='over';navigator.serviceWorker.register('/makes.js?0,0,over')},1000)"; } # SIZE HOW
replaces() { echo "title first"; typed "evil.localhost:$port/page?second,(async()=>{while(!navigator.serviceWorker.controller)await%20new%20Promise(r=>setTimeout(r,50));new%20BroadcastChannel('over').postMessage(0);const%20a=fetch('/made').then(a=>a.arrayBuffer()).then(b=>'after%20'+b.byteLength,e=>'cut%20off');document.title='busy';setTimeout(async()=>{const%20end=Date.now()+5000;while(Date.now()%3Cend);document.title=await%20a},0)})()"
        printf '%s\n' "title busy" "key 2 49 2" "title over" "key 3 50 2" "title after $1"; } # SIZE
run loads-served-over "$(replaced 7000000 whole)" < <(replaces 7000000)
# Also in three hundred pieces, each of which alone would be more than may be on its way.
run loads-served-over-fine "$(replaced 300000 fine)" < <(replaces 300000)
# What waited comes all the same, and in order: a file that a worker passed on, when its user has thought for four seconds; and what a page reads after it was busy for five.
run saves-worker-counts "$evil/makes?0,0,/counts?500000000" < <(printf '%s\n' "title makes files" "click 600 300" "asks evil.localhost gives you a file|||counts.txt|1|Save/Do not save" "sleep 4000" "key 28 13 0" "saves counts.txt|in ~/downloads"; holds VmHWM
    echo "sh curl -s '127.0.0.1:$port/counts?500000000' | cmp - \"\$HOME/downloads/counts.txt\" >&2 && rm \"\$HOME/downloads/counts.txt\"")
run loads-drains "$evil/page?begins,fetch('/counts?500000000').then(async a=>{document.title='busy';await new Promise(r=>setTimeout(r,300));const end=Date.now()+5000;while(Date.now()%3Cend);let at=0,right=true;for(const one=a.body.getReader();;){const {done,value}=await one.read();if(done)break;for(let i=0;i%3Cvalue.length;i+=Math.min(4093,value.length-1-i)||1)if(value[i]!==(at+i)%25251)right=false;at+=value.length}document.title=['drained',at,right].join(' ')})" \
    < <(printf '%s\n' "title busy" "title drained 500000000 true")
# What is given up while it waits gives its place back: a page that asked one server for all that it may, was busy, and gives all of it up, twice, gets what it asks for then; and so does a worker whose user has said no six times.
run loads-withdrawn "$evil/page?begins,(async()=>{for(const round of [1,2]){const c=new AbortController;await Promise.all([1,2,3,4,5].map(i=>fetch('/counts?100000000,'+round+i,{signal:c.signal})));await new Promise(r=>setTimeout(r,300));const end=Date.now()+3000;while(Date.now()%3Cend);c.abort()}await (await fetch('/second.html')).text();document.title='after'})()" \
    < <(echo "title after")
# And so it does when nothing else happens then: the lines end, and do not wait for the next load.
held() { echo "sh own=\$(pgrep -P \$BROWSER -f '^WebKitNetworkProcess '); [ -n \"\$own\" ] || exit 1; for i in \$(seq $1); do now=\$(ss -Htnp state established 'dport = :$port' | awk '\$1 > 0' | grep -c \"pid=\$own,\"); [ \"\$now\" = $2 ] && break; sleep .5; done; echo \"not taken: \$now\" >&2; [ \"\$now\" = $2 ]"; }
run loads-withdrawn-idle "$evil/page?begins,(async()=>{const c=new AbortController;await Promise.all([1,2,3,4,5].map(i=>fetch('/counts?200000000,w'+i,{signal:c.signal})));document.title='busy';setTimeout(()=>{const end=Date.now()+5000;while(Date.now()%3Cend);c.abort();document.title='given up'},300)})()" < <(echo "title busy"; held 8 5; echo "title given up"; held 10 0)
run saves-worker-refused "$evil/makes?0,0,/counts?100000000" < <(echo "title makes files"; more=; for i in 1 2 3 4 5 6 7; do printf '%s\n' "click 600 300" "asks evil.localhost gives you a file|||counts.txt|1|Save/Do not save$more" "sleep 1000" "key 1 27 0" "asks"; more="/No more of these"; done; echo "title makes files")
# Who asks one server for something at once and waits for it, and does nothing else meanwhile, gets it, though all that it may have of that server is held by what it has not taken yet: a page, and a worker.
run loads-sync "$evil/page?begins,(async()=>{const all=await Promise.all([1,2,3,4,5].map(i=>fetch('/counts?20000000,s'+i)));const end=Date.now()+1500;while(Date.now()%3Cend);const x=new XMLHttpRequest;x.open('GET','/second.html',false);x.send();let n=0;for(const a of all)n+=(await a.arrayBuffer()).byteLength;document.title=['after',x.status,n].join(' ')})()" < <(echo "title after 200 100000000")
run loads-sync-worker "$evil/page?begins,w=new Worker(URL.createObjectURL(new Blob(['('+(async b=>{const all=await Promise.all([1,2,3,4,5].map(i=>fetch(b+'/counts?20000000,w'+i)));const end=Date.now()+1500;while(Date.now()%3Cend);const x=new XMLHttpRequest;x.open('GET',b+'/second.html',false);x.send();let n=0;for(const a of all)n+=(await a.arrayBuffer()).byteLength;postMessage(['after',x.status,n].join(' '))})+')('+JSON.stringify(location.origin)+')'])));w.onmessage=e=>document.title=e.data" < <(echo "title after 200 100000000")
# The same with a script that a worker asks for in its midst, and with a question for leave that has to come before the answer.
run loads-sync-imports "$evil/page?begins,w=new Worker(URL.createObjectURL(new Blob(['('+(async b=>{await Promise.all([1,2,3,4,5].map(i=>fetch(b+'/counts?20000000,m'+i)));const end=Date.now()+1500;while(Date.now()%3Cend);importScripts(b+'/takes.js?0');postMessage('after '+typeof names)})+')('+JSON.stringify(location.origin)+')'])));w.onmessage=e=>document.title=e.data" < <(echo "title after number")
run loads-sync-asks "$evil/page?begins,(async()=>{const b='//site1.localhost:$port';await Promise.all([1,2,3,4,5].map(i=>fetch(b+'/counts?20000000,q'+i,{mode:'no-cors'})));const end=Date.now()+1500;while(Date.now()%3Cend);const x=new XMLHttpRequest;x.open('GET',b+'/shared',false);x.setRequestHeader('x-own','1');x.send();document.title='after '+x.status})()" < <(echo "title after 200")
# And all at once: two workers wait for one load each, and then the page's own script does too, through which the workers' data has to come.
run loads-sync-both "$evil/page?begins,(async()=>{const asks=b=>{const x=new XMLHttpRequest;x.open('GET',b,false);x.send();return x.status};await Promise.all([1,2,3,4,5].map(i=>fetch('/counts?20000000,z'+i)));let n=0;const all=[1,2].map(i=>{const w=new Worker(URL.createObjectURL(new Blob(['const asks='+asks+';postMessage(0);postMessage(asks('+JSON.stringify(location.origin+'/counts?9000000,y'+i)+'))'])));return new Promise(done=>{let first=true;w.onmessage=e=>{if(first){first=false;if(++n===2){const end=Date.now()+700;while(Date.now()%3Cend);document.title='asked '+asks('/second.html')}}else done(e.data)}})});document.title='after '+(await Promise.all(all)).join(' ')})()" < <(echo "title after 200 200")
# Such a load may be led on, and has to ask for leave at the new address too; and a worker may wait for the very file that it is fetching.
run loads-sync-led "$evil/page?begins,(async()=>{const b='http://site1.localhost:$port';await Promise.all([1,2,3,4,5].map(i=>fetch(b+'/counts?20000000,r'+i,{mode:'no-cors'})));const end=Date.now()+1500;while(Date.now()%3Cend);const x=new XMLHttpRequest;x.open('GET',b+'/leads?1,'+b+'/shared',false);x.setRequestHeader('x-own','1');x.send();document.title='after '+x.status})()" < <(echo "title after 200")
run loads-sync-same "$evil/page?begins,w=new Worker(URL.createObjectURL(new Blob(['('+(async b=>{await Promise.all([2,3,4,5].map(i=>fetch(b+'/counts?20000000,x'+i)));const a=new XMLHttpRequest;a.open('GET',b+'/counts?20000000,x1');await new Promise(done=>{a.onreadystatechange=()=>a.readyState===2%26%26done();a.send()});const end=Date.now()+1500;while(Date.now()%3Cend);const x=new XMLHttpRequest;x.open('GET',b+'/counts?20000000,x1',false);x.send();postMessage('after '+x.status)})+')('+JSON.stringify(location.origin)+')'])));w.onmessage=e=>document.title=e.data" < <(echo "title after 200")
# A worker's load may also be answered by its website's service worker, which has to ask the server itself for it.
run loads-sync-served "$evil/page?begins,(async()=>{await navigator.serviceWorker.register('/makes.js?0,0,/second.html');await navigator.serviceWorker.ready;while(!navigator.serviceWorker.controller)await new Promise(r=>setTimeout(r,50));w=new Worker(URL.createObjectURL(new Blob(['('+(async b=>{const all=await Promise.all([1,2,3,4,5].map(i=>fetch(b+'/counts?20000000,v'+i)));const end=Date.now()+1500;while(Date.now()%3Cend);const x=new XMLHttpRequest;x.open('GET',b+'/made',false);x.send();let n=0;for(const a of all)n+=(await a.arrayBuffer()).byteLength;postMessage(['after',x.status,/second/.test(x.responseText),n].join(' '))})+')('+JSON.stringify(location.origin)+')'])));w.onmessage=e=>document.title=e.data})()" < <(echo "title after 200 true 100000000")
# The same where the service worker has asked for it already, as an ordinary load that waits for its place, when the worker begins to wait.
run loads-sync-served-late "$evil/page?begins,(async()=>{await navigator.serviceWorker.register('/makes.js?0,0,once:/second.html');await navigator.serviceWorker.ready;while(!navigator.serviceWorker.controller)await new Promise(r=>setTimeout(r,50));w=new Worker(URL.createObjectURL(new Blob(['('+(async b=>{const all=await Promise.all([1,2,3,4,5].map(i=>fetch(b+'/counts?20000000,u'+i)));fetch(b+'/made').catch(()=>0);const end=Date.now()+1500;while(Date.now()%3Cend);const x=new XMLHttpRequest;x.open('GET',b+'/made',false);x.send();let n=0;for(const a of all)n+=(await a.arrayBuffer()).byteLength;postMessage(['after',x.status,/second/.test(x.responseText),n].join(' '))})+')('+JSON.stringify(location.origin)+')'])));w.onmessage=e=>document.title=e.data})()" < <(echo "title after 200 true 100000000")
# And where its server is another website's, whose leave it needs first, and the load is of little weight.
run loads-sync-served-asks "$evil/page?begins,(async()=>{await navigator.serviceWorker.register('/makes.js?0,0,asks:http://site1.localhost:$port/shared');await navigator.serviceWorker.ready;while(!navigator.serviceWorker.controller)await new Promise(r=>setTimeout(r,50));w=new Worker(URL.createObjectURL(new Blob(['('+(async b=>{await Promise.all([1,2,3,4,5].map(i=>fetch('http://site1.localhost:$port/counts?20000000,s'+i,{mode:'no-cors'})));const end=Date.now()+1500;while(Date.now()%3Cend);const x=new XMLHttpRequest;x.open('GET',b+'/made',false);x.send();postMessage(['after',x.status,/shared/.test(x.responseText)].join(' '))})+')('+JSON.stringify(location.origin)+')'])));w.onmessage=e=>document.title=e.data})()" < <(echo "title after 200 true")
# Loads that are led on have to ask for leave anew. Five at once, all that a page may have of one server, do not wait for each other's places.
run loads-led-asks "$evil/page?begins,(async()=>{const b='http://site1.localhost:$port';const all=await Promise.all([1,2,3,4,5,6].map(i=>fetch(b+'/leads?5,'+b+'/shared?'+i,{headers:{'x-own':'1'}}).then(a=>a.status)));document.title='after '+all.join(' ')})()" < <(echo "title after 200 200 200 200 200 200")
# (Four leave a place free: where that one is red too, it is not the places.)
run loads-led-few "$evil/page?begins,(async()=>{const b='http://site1.localhost:$port';const all=await Promise.all([1,2,3,4].map(i=>fetch(b+'/leads?4,'+b+'/shared?few'+i,{headers:{'x-own':'1'}}).then(a=>a.status)));document.title='after '+all.join(' ')})()" < <(echo "title after 200 200 200 200")
# Its user may think for longer than a minute, which is as long as a server may be silent.
run saves-worker-thinks "$evil/makes?0,0,/counts?50000000" < <(printf '%s\n' "title makes files" "click 600 300" "asks evil.localhost gives you a file|||counts.txt|1|Save/Do not save" "sleep 75000" "key 28 13 0" "saves counts.txt|in ~/downloads")
# Nor does a file pile up on its way to the disk, when its user has said yes.
run saves-worker-floods "$evil/makes?600000000,600000000,tells:floods" < <(printf '%s\n' "title makes files" "click 600 300" "asks evil.localhost gives you a file|||made.txt|1|Save/Do not save" "sleep 600" "key 28 13 0" "saves made.txt|in ~/downloads"; holds VmHWM; echo "sh [ \"\$(stat -c %s \"\$HOME/downloads/made.txt\")\" = 600000000 ] && rm \"\$HOME/downloads/made.txt\"")
# That depends on how fast the disk is. Here nothing at all is written for eight seconds, in the midst of the file, and what the worker makes meanwhile may not pile up anywhere.
# The file that the network's process has open tells when to begin: it comes to ~/downloads only when it is whole.
# Some 280 pieces of a megabyte each fit into the socket between the two processes and count for neither of them, so the file is longer than that and the limit together.
run saves-worker-stops "$evil/makes?1000000000,1000000000,tells:stops" <<STEPS
title makes files
click 600 300
asks evil.localhost gives you a file|||made.txt|1|Save/Do not save
sh net=\$(pgrep -P \$BROWSER -f '^WebKitNetworkProcess '); [ -n "\$net" ] && (for i in \$(seq 3000); do at=\$(find -L /proc/\$net/fd -maxdepth 1 -type f -size +1M -printf '%s\\n' | head -n 1); [ -n "\$at" ] && break; sleep .01; done; kill -STOP \$net; for s in 1 2 3 4 5 6 7 8; do sleep 1; echo "\$s s: \$(for p in \$(pgrep -P \$BROWSER -f '^WebKit(Web|Network)Process'); do sed -nE 's/^(RssAnon|RssShmem):[^0-9]*([0-9]+) kB/\2/p' /proc/\$p/status | tr '\n' ' '; echo -n '| '; done) \$(grep ^Shmem: /proc/meminfo)"; done > moved; for p in \$(pgrep -P \$BROWSER -f '^WebKit(Web|Network)Process'); do sed -nE "s/^VmHWM:[^0-9]*([0-9]+) kB/\1 \$(cut -d ' ' -f 1 /proc/\$p/comm) \$at/p" /proc/\$p/status; done > stopped; kill -CONT \$net) > /dev/null 2>&1 &
key 28 13 0
saves made.txt|in ~/downloads
sh cat moved stopped >&2; sort -n stopped | tail -n 1 | { read most who at; [ "\$most" -gt 20000 ] && [ "\$most" -lt 400000 ] && [ "\$at" -lt 300000000 ]; }
sh [ "\$(stat -c %s "\$HOME/downloads/made.txt")" = 1000000000 ] && rm "\$HOME/downloads/made.txt"
STEPS
# And where the disk alone is slow, and all the rest of the network's process goes on taking what comes: the one thread that writes the file is held (by root, for no other may hold a
# thread of a process that is not its child), the one that has written the most.
cat > holds.py <<'HOLDS'
import ctypes, os, sys, time
libc = ctypes.CDLL(None, use_errno=True); libc.ptrace.argtypes = [ctypes.c_long, ctypes.c_long, ctypes.c_void_p, ctypes.c_void_p]
def ptrace(what, thread):
    if libc.ptrace(what, thread, None, None): sys.exit(f'ptrace {what:#x}: {os.strerror(ctypes.get_errno())}')
thread = int(sys.argv[1]); ptrace(0x4206, thread); ptrace(0x4207, thread); os.waitpid(thread, 0x40000000); print('holds', open(f'/proc/{thread}/comm').read().strip(), flush=True)
time.sleep(float(sys.argv[2])); ptrace(17, thread)
HOLDS
slowly() { cat <<STEPS # RUN FILE SIZE: its words and numbers go to files with the name of the run
title makes files
click 600 300
asks evil.localhost gives you a file|||$2|1|Save/Do not save
sh net=\$(pgrep -P \$BROWSER -f '^WebKitNetworkProcess '); [ -n "\$net" ] && (for i in \$(seq 3000); do at=\$(find -L /proc/\$net/fd -maxdepth 1 -type f -size +1M -printf '%s\\n' | head -n 1); [ -n "\$at" ] && break; sleep .01; done; writer=\$(for one in /proc/\$net/task/*; do echo "\$(sed -nE 's/^wchar: //p' \$one/io) \${one##*/}"; done | sort -n | tail -n 1 | cut -d ' ' -f 2); sudo -n python3 holds.py \$writer 8 > $1.words 2>&1 & for s in 1 2 3 4 5 6 7; do sleep 1; echo "\$s s, written \$(find -L /proc/\$net/fd -maxdepth 1 -type f -size +1M -printf '%s ') own: \$(for p in \$(pgrep -P \$BROWSER -f '^WebKit(Web|Network)Process'); do tr '\\0' ' ' < /proc/\$p/cmdline | cut -d ' ' -f 1 | tr '\\n' ' '; sed -nE 's/^RssAnon:[^0-9]*([0-9]+) kB/\\1/p' /proc/\$p/status | tr '\\n' ' '; done)"; done > $1.moved; for p in \$(pgrep -P \$BROWSER -f '^WebKit(Web|Network)Process'); do sed -nE "s/^VmHWM:[^0-9]*([0-9]+) kB/\\1 \$at/p" /proc/\$p/status; done > $1.most) > /dev/null 2>&1 &
key 28 13 0
sleep 9000
saves $2|in ~/downloads
sh cat $1.words $1.moved $1.most >&2; grep -q ^holds $1.words && sort -n $1.most | tail -n 1 | { read most at; [ "\$most" -gt 20000 ] && [ "\$most" -lt 400000 ] && [ "\$at" -lt 300000000 ]; }
sh [ "\$(stat -c %s "\$HOME/downloads/$2")" = $3 ] && rm "\$HOME/downloads/$2"
STEPS
}
run saves-worker-slow "$evil/makes?1000000000,1000000000,tells:slow" < <(slowly saves-worker-slow made.txt 1000000000)
# The same where the worker passes on what its server gives: the rest of it waits with the server.
run saves-worker-passes-slow "$evil/makes?0,0,/heavy?600000002" < <(slowly saves-worker-passes-slow heavy.txt 600000002)
# A file that the worker has in one piece goes in many, and the last of them is a short one.
run saves-worker-whole "$evil/makes?100000017,100000017,whole" < <(printf '%s\n' "title makes files" "click 600 300" "asks evil.localhost gives you a file|||made.txt|1|Save/Do not save" "sleep 600" "key 28 13 0" "saves made.txt|in ~/downloads"; echo "sh [ \"\$(stat -c %s \"\$HOME/downloads/made.txt\")\" = 100000017 ] && rm \"\$HOME/downloads/made.txt\"")
# Nor does the new version of a worker take away what the old one had given whole while its user still thinks.
run saves-worker-over "$evil/makes?17000,17000,whole" < <(printf '%s\n' "title makes files" "click 600 300" "asks $file"; typed "evil.localhost:$port/page?second,(async()=>{const%20s=navigator.serviceWorker;while(!s.controller)await%20new%20Promise(r=>setTimeout(r,50));s.oncontrollerchange=()=>document.title='over';await%20new%20Promise(r=>setTimeout(r,1000));s.register('/makes.js?0,0,over')})()"
    printf '%s\n' "title over" "sleep 1000" "key 2 49 2" "asks $file" "key 28 13 0" "saves made.txt|in ~/downloads")
# An ordinary new version waits until its website has no page open, and also until the old one has made the file that its user has chosen, or its user gives that up. One that asks for its turn at once gets it, and the file breaks off.
version() { here "evil.localhost:$port/page?second,navigator.serviceWorker.register('/makes.js?0,0,next:came-$1').then(async%20one=>{while(!one.waiting)await%20new%20Promise(r=>setTimeout(r,50));document.title='one%20waits'})"; echo "title one waits"; here "bank.localhost:$port/page?here,0"
    printf '%s\n' "title here" "sh ! curl -sf -m 3 '127.0.0.1:$port/after?came-$1' > /dev/null"; } # NAME
for how in saves-worker-next saves-worker-next-cross; do run $how "$evil/makes?17000,17000,after:$how" < <(printf '%s\n' "title makes files" "click 600 300" "asks $file" "sleep 600" "key 28 13 0" "saves made.txt|1 kB so far"; version $how
    if [ $how = saves-worker-next ]; then printf '%s\n' "sh curl -sf '127.0.0.1:$port/now?$how' > /dev/null" "saves made.txt|in ~/downloads" "sh [ \"\$(stat -c %s \"\$HOME/downloads/made.txt\")\" = 17000 ] && rm \"\$HOME/downloads/made.txt\""; else printf '%s\n' "click 545 617" "saves"; fi
    echo "sh curl -sf -m 20 '127.0.0.1:$port/after?came-$how' > /dev/null"); done
run saves-worker-next-hurries "$evil/makes?17000,17000,after:hurries" < <(printf '%s\n' "title makes files" "click 600 300" "asks $file" "sleep 600" "key 28 13 0" "saves made.txt|1 kB so far"
    here "evil.localhost:$port/page?second,(async()=>{const%20s=navigator.serviceWorker;s.oncontrollerchange=()=>document.title='over';s.register('/makes.js?0,0,over')})()"; printf '%s\n' "title over" "saves made.txt|Not saved: it broke off")
# While its user thinks, a worker goes on with other things and its memory is cleaned: the file that waits is not garbage, whichever kind of stream it comes from.
# (rests has the same stream as bytes, and leaves no garbage: where that one alone is red, it was the cleaning.)
for how in plain bytes rests; do run saves-worker-$how "$evil/makes?5000000,5000000,$how:$how" <<STEPS
title makes files
click 600 300
asks evil.localhost gives you a file|||made.txt|1|Save/Do not save
sh curl -sf -m 30 '127.0.0.1:$port/after?$how' > /dev/null
sleep 600
key 28 13 0
saves made.txt|in ~/downloads
STEPS
done
# The address of such a file may be typed where no page of its website is open, and its page may be left while its user thinks. What the worker had given by then is whole.
run saves-worker-typed "$evil/makes?17000" < <(printf '%s\n' "title makes files" "key 38 12 2" "type bank.localhost:$port/page?here,0" "key 28 13 0" "title here" "key 38 12 2" "type evil.localhost:$port/made" "key 28 13 0" \
    "asks evil.localhost gives you a file|||made.txt|1|Save/Do not save" "sleep 15000" "asks evil.localhost gives you a file|||made.txt|1|Save/Do not save" "key 28 13 0" "saves made.txt|in ~/downloads")
run saves-worker-asked-whole "$evil/makes?17000" < <(printf '%s\n' "title makes files" "click 600 300" "asks evil.localhost gives you a file|||made.txt|1|Save/Do not save" "key 38 12 2" "type bank.localhost:$port/page?here,0" "key 28 13 0" "title here" "sleep 15000" \
    "asks evil.localhost gives you a file|||made.txt|1|Save/Do not save" "key 28 13 0" "saves made.txt|in ~/downloads")
# While such a file is asked about or comes in, its worker stays, and with it its place among those that the browser has for workers without a page. When its user ends the file the worker ends too,
# also where another page of its website is open.
for how in saves-worker-freed saves-worker-freed-beside saves-worker-freed-asked; do run $how "$evil/makes?17000,17000,beats:$how" < <(echo "title makes files"
    [ $how != saves-worker-freed-beside ] || printf '%s\n' "key 20 20 2" "type other.evil.localhost:$port/page?beside,0" "key 28 13 0" "title beside" "key 2 49 2" "title makes files"
    lives="sh [ \"\$(curl -s 'http://127.0.0.1:$port/since?$how')\" -lt 3 ]"; printf '%s\n' "click 600 300" "asks $file"
    [ $how = saves-worker-freed-asked ] || printf '%s\n' "sleep 600" "key 28 13 0" "saves made.txt|13 kB so far"; printf '%s\n' "$lives" "key 38 12 2" "type bank.localhost:$port/page?here,0" "key 28 13 0" "title here" "sleep 15000"
    if [ $how = saves-worker-freed-asked ]; then printf '%s\n' "asks $file" "$lives" "key 1 27 0" "asks"; else printf '%s\n' "saves made.txt|13 kB so far" "$lives" "click 545 617" "saves"; fi
    printf '%s\n' "sleep 20000" "sh gone=\$(curl -s 'http://127.0.0.1:$port/since?$how'); echo \"silent for \$gone s\" >&2; [ \"\$gone\" -ge 4 ]"); done
run saves-worker-piles "$evil/makes?600000000,600000000,tells:piles" <<STEPS
title makes files
click 600 300
asks evil.localhost gives you a file|||made.txt|1|Save/Do not save
sh curl -s -m 5 '127.0.0.1:$port/after?piles' > /dev/null; all=\$(pgrep -d, -P \$BROWSER -f '^WebKit(Web|Network)Process'); ps -o rss=,args= -p "\$all" | cut -c1-60 >&2; kept=\$(ps -o rss= -p "\$all" | sort -n | tail -n 1); [ "\$kept" -lt 400000 ]
key 1 27 0
asks
title makes files
STEPS
# A server's No that comes with the flush counts as well, whether the file is renamed or copied: late.so says it for the browser's process, once for the file as it came and once for the copy under its hidden name.
cat > late.c <<'C'
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <unistd.h>
static int is(int file, const char* which)
{
    char name[64], path[4096] = "";
    snprintf(name, sizeof(name), "/proc/self/fd/%d", file);
    return getenv(which) && readlink(name, path, sizeof(path) - 1) > 0 && strstr(path, getenv(which));
}
int close(int file)
{
    int late = is(file, "LATE_CLOSE"), result = syscall(SYS_close, file);
    if (!late)
        return result;
    errno = ENOSPC;
    return -1;
}
int fsync(int file)
{
    if (is(file, "SLOW"))
        sleep(60);
    if (is(file, "LATE")) {
        errno = ENOSPC;
        return -1;
    }
    return syscall(SYS_fsync, file);
}
int flock(int file, int how)
{
    if (is(file, "NO_LOCK")) {
        errno = ENOLCK;
        return -1;
    }
    return syscall(SYS_flock, file, how);
}
C
cc -shared -fPIC -o late.so late.c || { say 1 "late.so was not built"; }
for how in saves-late saves-late-far; do run $how "$evil/file?flush.txt" <<'STEPS'
asks evil.localhost gives you a file of 17 kB|||flush.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves flush.txt|Not saved: there was no room for it
STEPS
done
late=$(mktemp -d /dev/shm/late.XXXXXX); mkdir -p home-saves-late-far; ln -s "$late" home-saves-late-far/downloads
# The window closes while the disk still takes the copy: the browser ends all the same, and nothing of the copy stays.
run saves-far-ends "$evil/file?flush.txt" <<'STEPS'
asks evil.localhost gives you a file of 17 kB|||flush.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves flush.txt|all here
sleep 700
sh [ -n "$(find "$HOME/downloads/" -name '.boosty-*')" ]
close?
notice A file is still on its way. Close once more, and it ends too.
STEPS
ends=$(mktemp -d /dev/shm/ends.XXXXXX); mkdir -p home-saves-far-ends; ln -s "$ends" home-saves-far-ends/downloads
# A place that gives no lock gets its file all the same: who cannot lock cannot take it for a left one either.
run saves-no-lock "$evil/file?flush.txt" <<'STEPS'
asks evil.localhost gives you a file of 17 kB|||flush.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves flush.txt|in ~/downloads
sh [ "$(ls -A "$HOME/downloads/")" = flush.txt ] && [ "$(wc -c < "$HOME/downloads/flush.txt")" = 17000 ]
STEPS
lockless=$(mktemp -d /dev/shm/lockless.XXXXXX); mkdir -p home-saves-no-lock; ln -s "$lockless" home-saves-no-lock/downloads
run saves-shut "$evil/file?shut.txt" <<'STEPS'
asks evil.localhost gives you a file of 17 kB|||shut.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves shut.txt|Not saved: ...
STEPS
mkdir -p home-saves-shut/downloads; chmod 555 home-saves-shut/downloads
# What lies on this computer is not saved from there.
cp "$page" near.odd; printf '<!doctype html><title>near</title><body style="margin:0"><a style="display:block;height:30px" href="near.odd">it</a><a style="display:block;height:30px" download href="near.odd">it</a>' > near.html
run saves-near "$PWD/near.html" <<'STEPS'
title near
click 5 75
notice Boosty cannot show a file of this kind.
key 30 1 2
notice
click 5 105
notice Boosty cannot show a file of this kind.
asks
saves
STEPS

run table "$page" <<'STEPS'
goes example.org => https://example.org/
goes example.org:81/x => https://example.org:81/x
goes localhost:8080/x => http://localhost:8080/x
goes 127.0.0.1 => http://127.0.0.1/
goes https://a.example/ü => https://a.example/%C3%BC
goes 192.168.1.1 => http://192.168.1.1/
goes 203.0.113.5 => https://203.0.113.5/
goes 3.14 => !This is not an address, and no search engine is named...
goes error: cannot open file => !This is not an address, and no search engine is named...
goes word => !This is not an address, and no search engine is named...
goes what? => !This is not an address, and no search engine is named...
goes c# => !This is not an address, and no search engine is named...
goes host/path?x => https://host/path?x
goes host.example#part => https://host.example/#part
goes mailto:a@b => !Boosty does not open "mailto:" addresses.
goes javascript:alert(1) => !Boosty does not open "javascript:" addresses.
goes data:text/html,x => !Boosty does not open "data:" addresses.
goes /etc/x y => file:///etc/x%20y
shows https://www.bank.example/ => www.|bank.example||lock
shows https://bank.example/login?x=1 => |bank.example|/login?x=1|lock
shows http://bank.example/ => http://|bank.example||open
shows https://bank.example:444/ => |bank.example|:444/|lock
shows https://bank.example@evil.example/ => |evil.example||lock
shows https://bank.example.evil.example/ => bank.example.|evil.example||lock
shows https://a.b.co.uk/ => a.|b.co.uk||lock
shows https://co.uk/ => |co.uk||lock
shows http://[::1]:8080/x => http://|[::1]|:8080/x|open
shows https://xn--80ak6aa92e.com/ => |xn--80ak6aa92e.com||lock
shows https://xn--mnchen-3ya.de/ => |münchen.de||lock
shows file:///home/a/%E2%80%AEtxt.exe => |/home/a/�txt.exe||none
shows https://bank.example/5000*x => |bank.example|/xxxxx...
shows https://bank.example.5000*x.evil.example/ => |an address that is too long to show||none
shows about:blank => |about:blank||none
shows blob:https://bank.example/1234 => |blob:|https://bank.example/1234|none
STEPS

# Files that the user gives to a page.
here_all='The page gets a copy and the file'"'"'s name, and not where it lies.'
for name in gives gives-not gives-again gives-dir gives-many gives-late gives-late-close; do
    mkdir -p "home-$name/papers/old"; printf 'words of mine' > "home-$name/notes.txt"; printf 'a letter' > "home-$name/papers/letter one.txt"; printf 'B' > "home-$name/papers/b.txt"; echo secret > "home-$name/.hidden"
    echo no > "home-$name/papers/shut"; chmod 0 "home-$name/papers/shut"
done
run gives "$evil/wants" <<STEPS
title wants
still
click 100 77
asks evil.localhost wants a file of yours|$here_all||~/|1|Give it/Give nothing|lib/,notes.txt,papers/
shot gives.png
type pa
asks evil.localhost wants a file of yours|$here_all||~/pa|1|Give it/Give nothing|papers/
key 15 9 0
asks evil.localhost wants a file of yours|$here_all||~/papers/|1|Give it/Give nothing|b.txt,letter one.txt,old/,shut
key 108 0 0
key 108 0 0
asks evil.localhost wants a file of yours|$here_all||~/papers/|1|Give it/Give nothing|b.txt,>letter one.txt,old/,shut
sleep 600
key 28 13 0
asks
title letter one.txt 8 a letter
still
click 600 500
title 8 bytes $(printf 'a letter' | python3 -c 'import sys,zlib; print("%08x" % zlib.crc32(sys.stdin.buffer.read()))')
# Nobody can say beforehand what the copy's directory is called.
sh [ "\$(ls \$HOME/lib/webkit/tmp | grep -cE '^give-[0-9]{8,20}-[0-9]{8,20}\$')" = 1 ]
key 20 20 2
title New page
key 2 49 2
key 17 23 2
title New page
sleep 500
sh [ "\$(ls \$HOME/lib/webkit/tmp | grep -c '^give-')" = 0 ]
STEPS
# A copy that its file server refuses at the end is none, whether it says so at the flush or at the close (late.so, below).
for how in gives-late gives-late-close; do run $how "$evil/wants" <<STEPS
title wants
still
click 100 77
asks evil.localhost wants a file of yours|$here_all||~/|1|Give it/Give nothing...
type no
key 15 9 0
sleep 600
key 28 13 0
asks evil.localhost wants a file of yours|$here_all|Boosty cannot make a copy for the page: there was no room for it....
sh ! ls \$HOME/lib/webkit/tmp | grep '^give-'
sleep 600
key 1 27 0
asks
title nothing given
STEPS
done
# A file whose server says no size, because it makes what is in it while it is read.
run gives-served "$evil/wants" <<STEPS
title wants
still
click 100 77
asks evil.localhost wants a file of yours|$here_all||~/|1|Give it/Give nothing...
key 30 1 2
type /proc/version
sleep 600
key 28 13 0
asks
title version $(wc -c < /proc/version | tr -d ' ') $(head -c 20 /proc/version)
STEPS
run gives-not "$evil/wants" <<STEPS
title wants
still
click 100 77
asks evil.localhost wants a file of yours|$here_all||~/|1|Give it/Give nothing|lib/,notes.txt,papers/
sleep 600
type papers
key 28 13 0
asks evil.localhost wants a file of yours|$here_all|This is a directory.|~/papers|1|Give it/Give nothing|papers/
sleep 600
type /none
key 28 13 0
asks evil.localhost wants a file of yours|$here_all|There is no such file.|~/papers/none|1|Give it/Give nothing|
sleep 600
key 30 1 2
type ~/papers/shut
key 28 13 0
asks evil.localhost wants a file of yours|$here_all|You may not read this file.|~/papers/shut|1|Give it/Give nothing|shut
sleep 600
key 30 1 2
type /dev/zero
key 28 13 0
asks evil.localhost wants a file of yours|$here_all|Boosty gives files only.|/dev/zero|1|Give it/Give nothing|zero
sleep 600
key 1 27 0
asks
title nothing given
STEPS
# What was chosen is known to one process of the page. Another one gets the page without it, whatever the engine has kept of the form.
run gives-again "$evil/wants" <<STEPS
title wants
still
click 100 77
asks evil.localhost wants a file of yours|$here_all||~/|1|Give it/Give nothing|lib/,notes.txt,papers/
sleep 600
type notes.txt
key 28 13 0
asks
title notes.txt 13 words of mine
key 20 20 2
type bank.localhost:$port/second.html
key 28 13 0
title the second page
short 3
sleep 2500
asleep 0
key 2 49 2
title notes.txt 13 words of mine
sh kill -9 \$PAGE
trouble This page has ended
key 19 18 2
title wants
trouble
sleep 1500
trouble
title wants
STEPS
# A form takes the file along: to its own website, to another one, on from there, and into a tab of its own. It goes there again only after a question, and then
# also from a process that was never given the file.
sent() { # NAME PAGE: a file is chosen there and the form sent; the steps after that on stdin
    mkdir -p "home-$1"; printf 'words of mine' > "home-$1/notes.txt"
    run "$1" "$2" < <(printf '%s\n' "title sends" "click 100 77" "asks evil.localhost wants a file of yours..." "type no" "key 15 9 0" "sleep 600" "key 28 13 0" "title has notes.txt" "click 600 300"; cat)
}
again="asks This page was the answer to a form...
sleep 600
key 28 13 0
title got 2 notes.txt words of mine"
sent sends "$evil/sends?/got?21" <<STEPS
title got 1 notes.txt words of mine
key 19 18 2
$again
STEPS
sent sends-other "$evil/sends?$bank/got?22" <<STEPS
title got 1 notes.txt words of mine
line http://|bank.localhost|:$port/got?22|open|here
key 105 0 4
line http://|evil.localhost|:$port/sends?$bank/got?22|open|here
title has notes.txt
STEPS
sent sends-on "$evil/sends?/on?$bank/got?23" <<STEPS
title got 1 notes.txt words of mine
line http://|bank.localhost|:$port/got?23|open|here
STEPS
sent sends-tab "$evil/sends-tab?$bank/got?24" <<STEPS
title got 1 notes.txt words of mine
line http://|bank.localhost|:$port/got?24|open|here
STEPS
mkdir -p home-sends-made; cat > home-sends-made/made.html <<PAGE
<!doctype html><meta charset="utf-8"><title>makes</title><body style="margin:0"><form method="post" enctype="multipart/form-data" action="$bank/got?27"><input type="submit" style="position:absolute;left:0;top:100px;width:640px;height:300px"></form>
<script>document.forms[0].addEventListener('formdata', event => event.formData.append('file', new File(['words made here'], 'made.txt')))</script>
PAGE
run sends-made "file://$PWD/home-sends-made/made.html" <<STEPS
title makes
click 600 300
title got 1 made.txt words made here
line http://|bank.localhost|:$port/got?27|open|here
STEPS
# The same in a frame of the page: when its process has ended and the page is loaded again, the page is there and stays, and its server gets nothing a second time.
sent sends-frame "$evil/sends-frame?/got?parent.document.title=document.title%3B28" <<STEPS
title got 1 notes.txt words of mine
sh kill -9 \$PAGE
trouble This page has ended
key 19 18 2
trouble
title sends
notice Boosty did not send the form again: this page may not have its files any more.
sleep 1500
trouble
title sends
loading 0
STEPS
# With a frame before it that is gone when the form goes, and back when the page is loaded again: the same frame has another place then.
sent sends-frames "$evil/sends-frames?/got?parent.document.title=document.title%3B29" <<STEPS
title got 1 notes.txt words of mine
sh kill -9 \$PAGE
trouble This page has ended
key 19 18 2
trouble
title sends
notice Boosty did not send the form again: this page may not have its files any more.
sleep 1500
trouble
title sends
loading 0
STEPS
# The form is sent again, and its server leads to another website, as with a session that has run out: one question, and that page.
sent sends-login "$evil/sends?/leads?$bank/page?login" <<STEPS
title accepted
key 19 18 2
asks This page was the answer to a form...
sleep 600
key 28 13 0
title login
asks
line http://|bank.localhost|:$port/page?login|open|here
STEPS
# One that its server sends on is asked about once more where it ended.
sent sends-on-again "$evil/sends?/on?$bank/got?30" <<STEPS
title got 1 notes.txt words of mine
line http://|bank.localhost|:$port/got?30|open|here
key 19 18 2
$again
STEPS
sent sends-killed "$evil/sends?/got?25" <<STEPS
title got 1 notes.txt words of mine
sh kill -9 \$PAGE
trouble This page has ended
key 19 18 2
$again
STEPS
sent sends-back "$evil/sends?$bank/got?26" <<STEPS
title got 1 notes.txt words of mine
key 38 12 2
type evil.localhost:$port/page?away,0
key 28 13 0
title away
sh n=0; for p in \$(pgrep -P \$BROWSER -f '^WebKitWebProcess '); do [ \$p = \$PAGE ] || { kill -9 \$p && n=1; }; done; [ \$n = 1 ]
sleep 500
key 105 0 4
$again
STEPS
# The engine tells a page that it has no word for whole directories, so this one asks for a file as any other does.
run gives-dir "$evil/wants?webkitdirectory" <<STEPS
title wants
still
click 100 77
asks evil.localhost wants a file of yours|$here_all||~/|1|Give it/Give nothing|lib/,notes.txt,papers/
sleep 600
key 1 27 0
asks
title nothing given
STEPS
run gives-many "$evil/wants?multiple" <<STEPS
title wants
still
click 100 77
asks evil.localhost wants files of yours|$here_all||~/|1|Give it/Give nothing|lib/,notes.txt,papers/
sleep 600
type notes.txt
key 28 13 0
asks evil.localhost wants files of yours|Chosen: notes.txt. Enter alone gives it to the page.||~/|1|Go on/Give nothing|lib/,notes.txt,papers/
sleep 600
type papers/b.txt
key 28 13 0
asks evil.localhost wants files of yours|Chosen: notes.txt, b.txt. Enter alone gives them to the page.||~/papers/|1|Go on/Give nothing|b.txt,letter one.txt,old/,shut
sleep 600
type none
key 28 13 0
asks evil.localhost wants files of yours|Chosen: notes.txt, b.txt. Enter alone gives them to the page.|There is no such file.|~/papers/none|1|Go on/Give nothing|
# What was wrong is looked for once more, and gives nothing by itself.
sleep 600
key 28 13 0
sleep 600
asks evil.localhost wants files of yours|Chosen: notes.txt, b.txt. Enter alone gives them to the page.|There is no such file.|~/papers/none|1|Go on/Give nothing|
key 30 1 2
key 14 8 0
key 28 13 0
asks
title notes.txt 13 words of mine, b.txt 1 B
STEPS


# The clipboard (Clipboard.h). PaperScreen.cpp holds one that others use too, and that may be slow, dead or unwilling.
# What the user drags stays in its page, and ends there however it ends. The page's first line is at 62.
run drag "$evil/drag" < <(printf '%s\n' "title drag" "press 20 180" "move 60 200" "drags a picture|refused" "shot drag.png" "move 450 182" "drags a picture|taken" "shot drag-taken.png" "release 450 182" "title begins takes words mine 0 ends copy" "drags" "move 200 420" "click 200 420"
    printf '%s\n' "title begins takes words mine 0 ends copy click 1" whole)
run drag-not "$evil/drag" < <(printf '%s\n' "title drag" "press 20 180" "move 60 200" "drags a picture|refused" "release 60 420" "title begins ends none" "drags" "press 20 180" "move 60 200" "drags a picture|refused" "move 450 182" "drags a picture|taken" "move 450 10" "title begins ends none begins leaves"
    printf '%s\n' "release 450 10" "title begins ends none begins leaves ends none" "drags" "press 20 180" "move 450 182" "move 455 184" "drags a picture|taken" "key 1 27 0" "drags" "release 455 184" "sleep 300" "click 200 420" "title begins ends none begins leaves ends none begins leaves ends none click 1" "tabs 1")
# Let go over a place that it was never over before.
run drag-quick "$evil/drag" < <(printf '%s\n' "title drag" "press 20 180" "move 60 200" "drags a picture|refused" "release! 450 182" "title begins takes words mine 0 ends copy" "drags")
run drag-text "$evil/drag" < <(printf '%s\n' "title drag" "click 20 122 2" "sleep 700" "press 20 122" "move 60 124" "drags a picture|refused" "move 450 122" "drags a picture|taken" "release 450 122" "title ends move a[] b[words]" "drags")
run drag-link "$evil/drag" < <(printf '%s\n' "title drag" "press 20 242" "move 100 300" "move 300 400" "drags nothing|refused" "release 300 400" "drags" "sleep 500" "line http://|evil.localhost|:$port/drag|open|here" "title ends none")
# The page says that something is dragged when its user has let go already, or it goes away meanwhile.
run drag-late "$evil/drag?slow" < <(printf '%s\n' "title drag" "press 20 180" "move 60 200" "release 60 200" "title begins ends none" "drags" "click 200 420" "title begins ends none click 1")
run drag-leaves "$evil/drag?leaves" < <(printf '%s\n' "title drag" "press 20 180" "move 60 200" "drags a picture|refused" "title the window's page" "drags" "release 60 200" "sleep 300" "title the window's page" "tabs 1")
run clip-field "$evil/clip" <<STEPS
title clip
clip old
still
click 200 84
type hello
title a[hello]
key 30 1 2
key 46 3 2
clip? hello
key 107 0 0
key 47 22 2
title a[hellohello]
key 30 1 2
key 45 24 2
clip? hellohello
title a[]
key 110 0 1
title a[hellohello]
type !
key 30 1 2
key 110 0 2
clip? hellohello!
key 30 1 2
key 111 0 1
title a[]
clip one\ntwo
key 47 22 2
title a[one two]
STEPS
# A page gets the markup of what a page here has copied, until somebody copies anything else: also when that has the same words.
run clip-rich "$evil/clip" <<STEPS
title clip
still
click 200 142
key 30 1 2
key 46 3 2
clip? bold word
click 200 212
key 47 22 2
title c[bold word] rich
clip bold word
click 400 212
key 47 22 2
title d[bold word] plain
click 200 142
key 30 1 2
key 46 3 2
clip? bold word
sleep 200
click 700 212
key 47 22 3
title e[bold word] plain
key 47 22 2
title e[bold wordbold word] rich
STEPS
# What is copied on one website and pasted on another brings its words, how they look and its links. A frame, a form, a box that lies over the page and names for the page's own scripts come along on the same website alone.
run clip-clean "$evil/clip?marks" <<STEPS
title clip
still
click 200 142
key 30 1 2
key 46 3 2
clip? bold word...
click 200 212
key 47 22 2
title c: bold rich and links box control form frame name
key 38 12 2
type bank.localhost:$port/clip?strict
key 28 13 0
title clip
still
click 200 212
key 47 22 2
title c: bold rich and links
STEPS
# The same with some of everything: of elements, attributes and style comes what is on a list and nothing else, and the words of what is not on it stay, but for what is embedded.
run clip-lists "$evil/clip?all" <<STEPS
title clip
still
click 200 142
key 30 1 2
key 46 3 2
clip? bold word...
click 200 212
key 47 22 2
title c: pasted
key 38 12 2
type bank.localhost:$port/clip?sees
key 28 13 0
title clip
still
click 200 212
key 47 22 2
title c: as it should be
STEPS
# The same with a list of choices in it, which stays behind alone, and takes nothing along that stood before it.
run clip-select "$evil/clip?all=select" <<STEPS
title clip
still
click 200 142
key 30 1 2
key 46 3 2
clip? bold word...
click 200 212
key 47 22 2
title c: pasted
key 38 12 2
type bank.localhost:$port/clip?sees
key 28 13 0
title clip
still
click 200 212
key 47 22 2
title c: as it should be
STEPS
# What is chosen may end inside details: what stands after them does not come along.
run clip-part "$evil/clip?part" <<STEPS
title clip
still
click 200 142
title chosen
key 46 3 2
clip? bold word...
key 38 12 2
type bank.localhost:$port/clip?rows
key 28 13 0
title clip
still
click 200 212
key 47 22 2
title c: bold word/Title/withinlast
STEPS
# An address comes along when it leads to a website, a mailbox or a telephone, a picture also as what it is; of several for one picture all have to be such.
run clip-links "$evil/clip?links" <<STEPS
title clip
still
click 200 142
key 30 1 2
key 46 3 2
clip? bold...
key 38 12 2
type bank.localhost:$port/clip?kept
key 28 13 0
title clip
still
click 200 212
key 47 22 2
title c: href http mailto tel, src data http, srcset http
STEPS
# A line has an end. What does not fit is not pasted, and that is said: when it is too long by itself, and when it is so beside what stands there.
run clip-long "$evil/clip" < <(printf '%s\n' "title clip" "still" "key 38 12 2" "clip $(printf 'x%.0s' {1..20000})" "key 47 22 2" "sleep 300" "notice!" "key 47 22 2" "notice This is too long for one line." "key 30 1 2" "notice" "clip $(printf 'x%.0s' {1..40000})" "key 47 22 2" "notice This is too long for one line.")
# A whole row with its end, on the same website and on another one: what is typed then stands in the next row, and none is empty.
run clip-row "$evil/clip?rows" <<STEPS
title clip
still
click 200 142 3
key 46 3 2
clip? first row...
click 200 212
key 47 22 2
title c: first row
type x
title c: first row/x
key 38 12 2
type bank.localhost:$port/clip?rows
key 28 13 0
title clip
still
click 200 212
key 47 22 2
title c: first row
type x
title c: first row/x
STEPS
# In front of a line that is there already: the two stand below each other, and nothing between them.
run clip-row-before "$evil/clip?rows" <<STEPS
title clip
still
click 200 142 3
key 46 3 2
clip? first row...
click 200 212
type there
title c: there
key 102 0 0
key 47 22 2
title c: first row/there
key 38 12 2
type bank.localhost:$port/clip?rows
key 28 13 0
title clip
still
click 200 212
type there
title c: there
key 102 0 0
key 47 22 2
title c: first row/there
STEPS
# What the user does while the clipboard is asked comes after what it holds.
run clip-order "$evil/clip" <<STEPS
title clip
clip one
clipboard slow 700
still
click 200 84
key 47 22 2
type two
title a[onetwo]
clipboard well
key 38 12 2
clipboard slow 700
key 47 22 2
type two
line editing|onetwo|start
STEPS
# What is pasted goes where the user was when they pressed the key, or nowhere: not to the page that came meanwhile, nor to the tab behind the one that closed
# itself, nor into the box that a page opened.
run clip-moves "$evil/clip?goes" <<STEPS
title clip
clip secret words
clipboard slow 1800
still
click 200 84
key 47 22 2
title here
type x
title a[x]
notice The page has changed, so nothing was pasted.
STEPS
run clip-closes "$evil/clip?opens" <<STEPS
title clip
clip secret words
still
click 400 400
title closes
tabs 2
still
clipboard slow 1800
click 200 84
key 47 22 2
title clip
tabs 1
type x
title a[x]
notice The page has changed, so nothing was pasted.
STEPS
run clip-asks "$evil/clip?asks" <<STEPS
title clip
clip secret words
still
clipboard slow 1800
click 200 84
key 47 22 2
sees evil.localhost says|Which words?|||1|Send/Send nothing
notice The page has changed, so nothing was pasted.
asks evil.localhost says|Which words?|||1|Send/Send nothing
key 1 27 0
title asked []
STEPS
# A click that waits behind a paste was meant for the page that was there, not for the one that has come meanwhile.
run clip-press-late "$evil/page?leads,onclick=()=>setTimeout(()=>{location='/page?came,onclick=()=>{document.title=%22clicked%22}'},800)" <<STEPS
title leads
clip secret words
still
clipboard slow 1800
click 200 84
key 47 22 2
click 300 300
title came
sleep 1500
title came
STEPS
# What the user pressed before the box was there does not answer it, though it is handed out later: the clipboard was asked meanwhile.
run clip-asks-early "$evil/clip?asks" <<STEPS
title clip
clip secret words
still
clipboard slow 1800
click 200 84
key 47 22 2
type xy
key 28 13 0
asks evil.localhost says|Which words?|||1|Send/Send nothing
sleep 2000
asks! evil.localhost says|Which words?|||1|Send/Send nothing
key 1 27 0
title asked []
STEPS
# Who has seen the box and answers it while the clipboard still says nothing has answered it.
run clip-asks-after "$evil/clip?asks" <<STEPS
title clip
clip secret words
still
clipboard slow 1900
click 200 84
key 47 22 2
asks evil.localhost says|Which words?|||1|Send/Send nothing
key 28 13 0
asks
title asked []
STEPS
# What the user writes after a new tab goes there, although all of it waited behind a paste.
run clip-follows "$evil/clip" <<STEPS
title clip
clip one
clipboard slow 1500
still
click 200 84
key 47 22 2
key 20 20 2
type word
title New page
line editing|word|start
key 2 49 2
title a[one]
STEPS
run clip-dead "$evil/clip" <<STEPS
title clip
clip one
clipboard dead
still
click 200 84
type x
key 47 22 2
type y
title a[xy]
notice The clipboard does not answer.
clipboard refuses
key 47 22 2
notice The clipboard did not do this.
key 30 1 2
notice
key 46 3 2
notice The clipboard did not do this.
clip! one
title a[xy]
STEPS
# The page takes its time over what it is told to copy (it is busy for half a second).
run clip-atonce "$evil/clip?slow" <<STEPS
title clip
clip old
still
click 200 84
type hello
title a[hello]
key 30 1 2
key 46 3 2
key 107 0 0
key 47 22 2
title a[hellohello]
STEPS
run clip-line "$evil/clip" <<STEPS
title clip
clip evil.localhost:$port/page?pasted\n
key 38 12 2
key 47 22 2
line editing|evil.localhost:$port/page?pasted|start
key 28 13 0
title pasted
key 38 12 2
key 46 3 2
clip? http://evil.localhost:$port/page?pasted
clip old
key 38 12 2
key 45 24 2
clip? http://evil.localhost:$port/page?pasted
line editing||start
key 1 27 0
key 33 6 2
key 47 22 2
find http://evil.localhost:$port/page?pasted|not here|keys
STEPS
run clip-secret "$evil/secret" <<STEPS
clip cat
asks evil.localhost wants to know who you are|It calls this place “Your bank”.|Name and password travel unencrypted: others may read them on the way.|,0|1|Send/Send nothing
key 47 22 2
asks evil.localhost wants to know who you are|It calls this place “Your bank”.|Name and password travel unencrypted: others may read them on the way.|cat,0|1|Send/Send nothing
key 15 9 0
type secret
key 30 1 2
key 46 3 2
sleep 300
clip! cat
key 45 24 2
sleep 300
clip! cat
asks evil.localhost wants to know who you are|It calls this place “Your bank”.|Name and password travel unencrypted: others may read them on the way.|cat,6|2|Send/Send nothing
clip right
key 47 22 2
asks evil.localhost wants to know who you are|It calls this place “Your bank”.|Name and password travel unencrypted: others may read them on the way.|cat,5|2|Send/Send nothing
key 1 27 0
STEPS
# Two megabytes are too much for the desktop, and five for the engine: of what stands behind a short text the desktop knows nothing.
for much in much=2 much=5 behind=5; do run "clip-${much/=/-}" "$evil/clip?$much" <<STEPS
title clip
clip old
still
click 400 400
title copied true
notice This is too much to copy. What was copied before is still there.
clip! old
# Below the notice, which lies over the page's first lines.
click 200 97
key 47 22 2
title a[old]
STEPS
done
run clip-control "$evil/clip?control" <<STEPS
title clip
still
click 400 400
title copied true
clip? a[31mb\nc	d
STEPS
# A copy of nothing that is text takes nothing away.
run clip-empty "$evil/clip?empty" <<STEPS
title clip
clip mine
still
click 400 400
title copied true
sleep 300
clip! mine
STEPS
# What a site writes for itself comes back to that site alone.
run clip-own "$evil/clip?own" <<STEPS
title clip
still
click 400 400
title copied true
clip? words
click 200 84
key 47 22 2
title got mine
key 38 12 2
type bank.localhost:$port/clip?own
key 28 13 0
title clip
still
click 200 84
key 47 22 2
title got nothing
key 20 20 2
type evil.localhost:$port/clip?own
key 28 13 0
title clip
still
click 200 84
key 47 22 2
title got mine
clip words
key 47 22 2
title got nothing
STEPS
# A page reads what is pasted into it, while it is pasted, and nothing else.
run clip-unasked "$evil/clip?reads" <<STEPS
title clip
clip secret
still
click 400 400
title refused []
click 200 84
key 47 22 2
title a[secret]
clip another
click 400 400
title refused [secret]
STEPS
# And it writes a short while after the user has done something there.
run clip-late "$evil/clip?late" <<STEPS
title clip
clip old
still
click 400 400
title late
sleep 300
clip! old
STEPS
run clip-menu "$evil/clip" <<STEPS
title clip
clip old
still
click 200 84
type hello
title a[hello]
key 30 1 2
right 30 84
list 1|0|Cut/Copy/Paste/-/(Back)/(Forward)/Reload
shot clip-menu.png
key 108 0 0
key 108 0 0
list 1|2|Cut/Copy/Paste/-/(Back)/(Forward)/Reload
sleep 600
key 28 13 0
clip? hello
key 107 0 0
right 30 84
list 1|0|...
key 108 0 0
sleep 300
key 1 27 0
list
key 30 1 2
key 111 0 0
title a[]
right 30 84
list 1|0|(Cut)/(Copy)/Paste/-/(Back)/(Forward)/Reload
key 108 0 0
list 1|3|(Cut)/(Copy)/Paste/-/(Back)/(Forward)/Reload
sleep 600
key 28 13 0
title a[hello]
STEPS

# What the tab keeps for its history and its loads (the step "count"; counted.py holds the numbers against the lines "# holds" below each).
# A page that puts 100,000 letters beside each address: each entry is that much larger, going back keeps all of them, and a new way from there drops what lay ahead.
states="n=(window.n||0)+1;onpopstate=()=>{document.title='back'};history.pushState('x'.repeat(100000),'','%23'+n);document.title='at '+n"
run count-states "$evil/act?$states" <<STEPS
title ready
still
count
# holds entries == 1 and frames == 1 and history.used < 20000
count
# holds [history.used, separate.used, entries, frames] == [at[1].history.used, at[1].separate.used, at[1].entries, at[1].frames]
click 600 300
title at 1
still
count
# holds entries == 2 and 200000 <= history.used - at[1].history.used < 205000
# holds current.used >= 200000 and current.used == largest.used
click 600 300
title at 2
still
count
# holds entries == 3 and 200000 <= history.used - at[3].history.used < 205000
# holds largest.used < 205000
key 105 0 4
title back
still
count
# holds entries == 3 and abs(history.used - at[4].history.used) < 5000
click 600 300
title at 3
still
count
# holds entries == 3 and abs(history.used - at[4].history.used) < 5000
key 105 0 4
title back
still
key 105 0 4
sleep 700
click 600 300
title at 4
still
count
# holds entries == 2 and abs(history.used - at[3].history.used) < 5000
STEPS
# No more than a hundred entries, whatever a page adds, and then the oldest goes with what it had.
run count-most "$evil/act?for(let%20i=0;i<60;++i)history.pushState('x'.repeat(10000),'','%23'+i);n=(window.n||0)+1;document.title='added%20'+n" <<STEPS
title ready
click 600 300
title added 1
still
count
# holds entries == 61 and 1200000 <= history.used < 1300000
sleep 11000
click 600 300
title added 2
still
count
# holds entries == 100 and 2000000 <= history.used < 2200000
STEPS
# What was typed into a page is kept with its entry when a page of another site takes its place, and once: the way back and forth adds nothing. The title, which holds the words too, is cut at 1000 letters and in the entry from the start.
written=$(printf 'w%.0s' {1..3000})
run count-form "$evil/window.html" <<STEPS
title the window's page
click 100 137
type $written
still
count
# holds entries == 1
key 38 12 2
type $bank/second.html
key 28 13 0
title the second page
still
count
# holds entries == 2 and 3000 <= largest.used - at[1].current.used < 8000
# holds current.used < 2000 and history.used - at[1].history.used < 10000
key 105 0 4
sleep 1000
still
key 106 0 4
title the second page
still
count
# holds entries == 2 and abs(history.used - at[2].history.used) < 3000
STEPS
# Each frame of a page has a part of its own. The page is "news" only until its frame is there.
run count-frames "$bank/framed?bank.localhost:$port/frame?1" <<STEPS
title frame 1
still
count
# holds entries == 1 and frames == 2
STEPS
# What was asked for and has not come is kept too, and goes when its user gives it up.
run count-waits "$evil/window.html" <<STEPS
title the window's page
still
count
# holds entries == 1
key 38 12 2
type bank.localhost:$port/never
key 28 13 0
line http://|bank.localhost|:$port/never|none|asked
sleep 500
count
# holds entries == 1 and navigations >= 1 and loads.used > at[1].loads.used
key 1 27 0
line http://|evil.localhost|:$port/window.html|open|here
sleep 1000
count
# holds entries == 1 and navigations <= at[1].navigations and loads.used <= at[1].loads.used
STEPS
# Twenty steps between two sites, each in a process of its own: only the page that is there and the two that the engine keeps for Back have a load on record. Then the same two again and again.
run count-sites "$evil/second.html" < <(printf '%s\n' "title the second page" still count "# holds entries == 1"
    for i in {1..10}; do printf '%s\n' "key 38 12 2" "type $bank/window.html" "key 28 13 0" "title the window's page" "key 38 12 2" "type $evil/second.html" "key 28 13 0" "title the second page"; done
    printf '%s\n' "sleep 1000" still count "# holds entries == 21 and navigations <= 3 and loads.used <= at[1].loads.used + 10000" "# holds history.used < 21 * 5000"
    for i in {1..10}; do printf '%s\n' "key 105 0 4" "title the window's page" "key 106 0 4" "title the second page"; done
    printf '%s\n' "sleep 1000" still count "# holds entries == 21 and navigations <= 3 and loads.used <= at[1].loads.used + 10000" "# holds history.used <= at[2].history.used + 21 * 200")

# What a page's process that somebody else has taken over can put before the user, or take from them.
# A page of this engine opens no list without a press on it: showPicker() is not there. The browser has its bounds all the same, and the offers-* have a browser that has it.
# FORGED=1: those whose messages the browser still has. "all": also the three that have to be written anew, for what they send is no message any more.
if [ -n "${FORGED:-}" ]; then
[ "$FORGED" != all ] || run forged-picture "$evil/forged.html?picture" < <(printf '%s\n' "title picture: ready" "press 600 300" "title picture: sent" "drags nothing|refused" "release 600 300" "drags" "sleep 300" "tabs 1")
run forged-name "$evil/forged.html?name" < <(printf '%s\n' "title name: ready" "click 600 300" "asks evil.localhost says|Honest|||0|Go on" "sleep 600" "key 28 13 0" "title name: both written over"
    printf '%s\n' "asks evil.localhost says|Honest|||0|Go on/No more of these")
run forged-menu "$evil/forged.html?menu" < <(printf '%s\n' "title menu: ready" "right 600 300" "list 1|0|(Back)/(Forward)/Reload" "key 1 27 0" "list" "title menu: sent" "sleep 700" "list")
[ "$FORGED" != all ] || run forged-reads "$evil/forged.html?reads" < <(printf '%s\n' "title reads: ready" "clip mine" "click 200 77" "key 47 22 2" "title reads: refused")
[ "$FORGED" != all ] || run forged-writes "$evil/forged.html?writes" < <(printf '%s\n' "title writes: ready" "click 200 77" "type words" "key 30 1 2" "key 46 3 2" "clip? words" "clip other" "title writes: sent" "sleep 500" "clip! other")
# The browser of the planted faults sends a page's start of a file 4 seconds late (900, no fault): by then another page is there, and the file is not that one's.
run late-data "$evil/hands?data:made.txt|http://bank.localhost:$port/page?there,0" <<'STEPS'
title there
asks An earlier page gives you a file of 17 kB|||made.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves made.txt|in ~/downloads
STEPS
# A page gets one list for a press, also when the engine gives it a second leave at its end: this one closes its list there and offers another.
run offers-twice "$evil/twice" <<'STEPS'
title twice
press 100 177
list 1|1|first/one/two
release 100 177
title asked twice
sleep 700
list
still
press 100 177
list 1|1|second/one/two
release 100 177
key 1 27 0
list
STEPS
# A list whose control lies below the lines of the files ends where they begin.
run offers-room "$evil/files" <<STEPS
title files
click 100 75
asks evil.localhost gives you a file of 17 kB|||report.txt|1|Save/Do not save
sleep 600
key 28 13 0
saves report.txt|in ~/downloads
click 100 75
asks evil.localhost gives you a file of 17 kB|||report.txt|1|Save/Do not save/No more of these
sleep 600
key 28 13 0
saves report.txt|in ~/downloads/report (2).txt|in ~/downloads
key 38 12 2
type evil.localhost:$port/offers?660
key 28 13 0
title offers
click 600 300
list 1|1|number 1/number 2/number 3/...
still
color! 250 574 292d2b
color! 250 631 292d2b
shot offers-room.png
STEPS
fi

tile() {
    timeout 90 "$(dirname "$boosty")/tiletest" > tiletest.out 2>&1; local r=$?; [ "$r" = 0 ] && grep -q '^TILE END 0 red$' tiletest.out; say $? "tiletest: the window on Halcyon's display ($(grep -c '^TILE ok' tiletest.out) ok, it ended with $r)"; grep -v '^TILE ok' tiletest.out | head -n 12 | cut -c1-200
}
[ -z "${ONLY:-}" ] || names=${ONLY/tiletest/}
printf '%s\n' $names | xargs -P 4 -I{} bash -c 'one {}'
for name in $names; do
    r=$(cat "$name.rc"); [ "$r" = 0 ] && grep -q 'pictures shown' "$name.out" && ! grep -q 'waited too long\|not written\|no such step\|paper: wrong' "$name.out" && ! grep 'were not told of' "$name.out" | grep -qv 'paper: 0 pixels'
    say $? "$name$([ "$r" = 0 ] || echo ": it ended with $r")"; grep -E 'waited|not written|no such|wrong|not told of' "$name.out" | sort | uniq -c | cut -c1-900; head -n 5 "$name.err" | cut -c1-200
done

for name in $names; do
    case $name in count-*) python3 -I "$here/counted.py" "$name.steps" "$name.out" > "$name.counted" 2>&1; say $? "$name: what was counted"; cut -c1-400 "$name.counted";; esac
done

case " $names " in *" keeps-no-list "*) [ -d home-keeps-no-list/lib/webkit/kept/cache ] && [ ! -e home-keeps-no-list/lib/webkit/kept/cache/AlternativeServices ] && [ -z "$(find home-keeps-no-list -name 'altsvc*')" ]
    say $? "keeps-no-list: what curl has left: $(ls home-keeps-no-list/lib/webkit/kept/cache | tr '\n' ' ')";; esac

# What lies in the homes now: each file whole, for its user and readable, nothing beside them, and nothing left where the engine wrote.
saved() { # RUN WANTED...: "NAME SIZE" each
    case " $names " in *" $1 "*) ;; *) return;; esac
    local is wanted; is=$(cd "home-$1/downloads" 2>/dev/null && find . -type f -printf '%P %s %m\n' | sort); wanted=$([ $# = 1 ] || printf '%s 644\n' "${@:2}" | sort)
    [ "$is" = "$wanted" ] && [ -z "$(find "home-$1" -name 'file-*')" ]; say $? "$1: what was saved: $(tr '\n' ';' <<< "$is")$(find "home-$1" -name 'file-*' | tr '\n' ' ')"
}
saved saves "report.txt 17000" "report (2).txt 17000" "made.txt 18"
saved saves-names "odd 700"
saved saves-link "beside.txt 17000" "report.txt 17000"
saved saves-behind; saved saves-elsewhere "theirs.txt 17000"; saved saves-after-dead "beside.txt 17000"; saved saves-typed; saved saves-seen; saved saves-back "back.txt 17000"; saved saves-cut; saved saves-close; saved saves-near; saved saves-shut
saved saves-dead
saved saves-most "f1 1" "f2 1" "f3 1" "f4 1" "f1 (2) 1"
saved saves-far "far.txt 17000"; saved saves-far-held "far.txt 17000"; saved saves-no-lock "flush.txt 17000"
saved saves-worker-cross; saved saves-short-worker-middle; saved saves-worker-kept; saved saves-worker-ends; saved saves-worker-asked-ends; saved saves-ninth; saved saves-visits "mine.txt 17000"; saved saves-silence-others "export.txt 17000"
saved saves-silence-stands "invoice.txt 17000"; saved saves-silence-moves; saved saves-fails-shuts; saved saves-fails-shuts-behind; saved saves-fails-orphan; saved saves-fails-passing; saved saves-cross-list; saved saves-cross-unpainted; saved saves-anew "two.txt 17000"; saved late-data "made.txt 17000"
saved saves-secure "whole.txt 17000"; saved saves-open "whole.txt 17000"; saved saves-worker-asked; saved saves-worker-asked-left; saved saves-worker-left; saved saves-worker-freed; saved saves-worker-freed-beside; saved saves-worker-freed-asked; saved saves-worker-killed; saved saves-worker-ahead "made.txt 17000"; saved saves-worker-first "made.txt 17000"; saved saves-worker-over "made.txt 17000"
saved saves-fails; saved saves-fails-behind; saved saves-gives-way "mine.txt 17000"; saved saves-eight; saved saves-silence; saved saves-silence-page "mine.txt 17000"; saved saves-shuts-room "late.txt 17000"
saved saves-goes "left.txt 17000"
saved saves-waits "other.txt 17000"
saved saves-lost-closed; saved saves-shuts "mine.txt 17000"; saved saves-shuts-late "late.txt 17000"; saved saves-shuts-alone "own.txt 17000"; saved saves-shuts-load "own.txt 17000"
saved saves-chunked "whole.txt 17000" "more.txt 17000"; saved saves-chunked-secure "whole.txt 17000"; saved saves-packed "words.txt 17000"; saved saves-worker "made.txt 17000"; saved saves-data "made.txt 17000"
saved saves-lent "lent.txt 17000"; saved saves-stored "kept.txt 17000"; saved saves-stored-led "kept.txt 17000"; saved saves-short-worker; saved saves-short-made; saved saves-full; saved saves-worker-large "made.txt 150000000"; saved saves-worker-piles; saved saves-worker-passes; saved saves-worker-counts; saved saves-worker-thinks "counts.txt 50000000"; saved saves-worker-refused; saved saves-worker-floods; saved saves-worker-plain "made.txt 5000000"; saved saves-worker-bytes "made.txt 5000000"; saved saves-worker-rests "made.txt 5000000"; saved saves-worker-typed "made.txt 17000"; saved saves-worker-asked-whole "made.txt 17000"; saved saves-no; saved saves-shuts-full
case " $names " in *" saves-far-ends "*) [ -z "$(ls -A "$ends")" ]; say $? "saves-far-ends: nothing of the copy stays";; esac
mountpoint -q home-saves-full && sudo -n umount home-saves-full
saved saves-short; saved saves-late; saved saves-late-far
rm -r "$far" "$late" "$held" "$ends" "$lockless"

if [ -n "${ONLY:-}" ]; then
    case " $ONLY " in *" tiletest "*) tile;; esac
    shown; echo "WINDOW END $red red"; [ "$red" = 0 ]; exit
fi

"$pagepaint" "file://$(realpath "$same")" pagepaint.png 1024 768 60 > pagepaint.out 2>&1; say $? "pagepaint paints the same page"
python3 - pagepaint.png same.png 62 <<'PY'
# The page's rectangle in the window is what the engine paints without one, point for point.
import struct, sys, zlib
def read(name):
    b = open(name, 'rb').read(); at = 8; data = b''
    while at < len(b):
        n, t = struct.unpack('>I4s', b[at:at + 8]); c = b[at + 8:at + 8 + n]; at += 12 + n
        if t == b'IHDR': w, h, depth, kind = struct.unpack('>IIBB', c[:10]); assert depth == 8 and kind in (2, 6)
        if t == b'IDAT': data += c
    s = 4 if kind == 6 else 3; raw = zlib.decompress(data); rows = []; prev = bytearray(w * s); at = 0
    for y in range(h):
        f = raw[at]; r = bytearray(raw[at + 1:at + 1 + w * s]); at += 1 + w * s
        for i in range(w * s):
            a = r[i - s] if i >= s else 0; u = prev[i]; c = prev[i - s] if i >= s else 0
            if f == 1: r[i] = (r[i] + a) & 255
            elif f == 2: r[i] = (r[i] + u) & 255
            elif f == 3: r[i] = (r[i] + (a + u) // 2) & 255
            elif f == 4:
                p = a + u - c; pa, pb, pc = abs(p - a), abs(p - u), abs(p - c); r[i] = (r[i] + (a if pa <= pb and pa <= pc else u if pb <= pc else c)) & 255
        rows.append(r); prev = r
    return w, h, [bytes(b''.join(r[i:i + 3] for i in range(0, w * s, s))) for r in rows]
w, h, page = read(sys.argv[1]); W, H, window = read(sys.argv[2]); top = int(sys.argv[3])
assert (W, H) == (w, h + top), (w, h, W, H)
wrong = [(x, y) for y in range(h) if page[y] != window[y + top] for x in range(w) if page[y][3 * x:3 * x + 3] != window[y + top][3 * x:3 * x + 3]]
print(f'{len(wrong)} of {w * h} points differ', wrong[:3], wrong[-3:]); sys.exit(1 if wrong else 0)
PY
say $? "the page's rectangle in the window is pagepaint's picture"
! grep -l -E "keeps the host.s root|has no fonts|pages have no fonts|did not take its rules" ./*.err; say $? "every page left the host's root and found its fonts"
tile
! grep -q 'it goes on' closes.out; say $? "a browser whose last page is closed ends"
sleep 3; left=$(pgrep -c -f 'WebKit(Web|Network)Process'); [ "$left" = 0 ]; say $? "no helper process is left: $left"
shown; echo "WINDOW END $red red"; [ "$red" = 0 ]
