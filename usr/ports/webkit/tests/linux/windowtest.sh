#!/bin/bash
# windowtest.sh BOOSTY PAGEPAINT DIR: the browser's window on a Linux machine, where it is drawn on paper (usr/boosty/PaperScreen.cpp): each run is one browser and
# a script of what its user does. window.html says in its title what reached it, and a step "title" waits for that. DIR is new; it gets the pictures and each run's words.
# With ONLY="run run" these alone.
set -uo pipefail
boosty=$1 pagepaint=$2; here=$(cd "$(dirname "$0")" && pwd); mkdir "$3" || exit 1; cd "$3" || exit 1; out=$PWD; red=0
say() { if [ "$1" = 0 ]; then echo "WINDOW ok $2"; else echo "WINDOW RED $2"; red=$((red + 1)); fi; }
export HOME=$out/home; mkdir "$HOME"; ulimit -c unlimited
page=$here/window.html same=$here/page.html; [ -f "$same" ] || same=$here/../page.html
names=
run() { # NAME ARGUMENT...: the steps come on stdin
    names="$names $1"; cat > "$1.steps"; printf '%s\n' "${@:2}" > "$1.arguments"
}
one() { # each run is a browser of its own, with a home of its own
    local name=$1 r=0; mkdir -p "home-$name"; mapfile -t arguments < "$name.arguments"; [ -n "${arguments[0]}" ] || arguments=()
    HOME=$PWD/home-$name timeout 150 "$boosty" "${arguments[@]}" < "$name.steps" > "$name.out" 2> "$name.err" || r=$?; echo "$r" > "$name.rc"
}
export -f one; export boosty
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

run many "$page" < <(echo "title the window's page"; for ((i = 0; i < 24; ++i)); do echo "key 20 20 2"; echo "title New page"; done; echo still; echo "shot many.png"; echo whole
    for ((i = 0; i < 23; ++i)); do echo "key 17 23 2"; done; echo "title the window's page"; echo still; echo "shot one.png"; echo whole)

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
# The user's way back to the answer of a form ends with a notice, and costs the page that is there nothing.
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
notice This page was the answer to a form. To see it again, send the form again.
line http://|evil.localhost|:$port/page?one,0|open|here
trouble
loading 0
sleep 500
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
notice This page was the answer to a form. To see it again, send the form again.
line http://|bank.localhost|:$port/second.html|open|here
trouble
loading 0
sleep 500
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
notice Boosty cannot show a file of this kind, and it cannot save files yet.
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
run behind-most "$evil/links" < <(echo "title links"; for ((i = 0; i < 19; ++i)); do echo "key 20 20 2"; echo "title New page"; done; printf '%s\n' "key 2 49 2" "title links" "middle 100 117" "notice So many pages are open..." "tabs 20")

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

tile() {
    timeout 90 "$(dirname "$boosty")/tiletest" > tiletest.out 2>&1; local r=$?; [ "$r" = 0 ] && grep -q '^TILE END 0 red$' tiletest.out; say $? "tiletest: the window on Halcyon's display ($(grep -c '^TILE ok' tiletest.out) ok, it ended with $r)"; grep -v '^TILE ok' tiletest.out | head -n 12 | cut -c1-200
}
[ -z "${ONLY:-}" ] || names=${ONLY/tiletest/}
printf '%s\n' $names | xargs -P 4 -I{} bash -c 'one {}'
for name in $names; do
    r=$(cat "$name.rc"); [ "$r" = 0 ] && grep -q 'pictures shown' "$name.out" && ! grep -q 'waited too long\|not written\|no such step\|paper: wrong' "$name.out" && ! grep 'were not told of' "$name.out" | grep -qv 'paper: 0 pixels'
    say $? "$name$([ "$r" = 0 ] || echo ": it ended with $r")"; grep -E 'waited|not written|no such|wrong|not told of' "$name.out" | sort | uniq -c | cut -c1-900; head -n 5 "$name.err" | cut -c1-200
done

if [ -n "${ONLY:-}" ]; then
    case " $ONLY " in *" tiletest "*) tile;; esac
    echo "WINDOW END $red red"; [ "$red" = 0 ]; exit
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
echo "WINDOW END $red red"; [ "$red" = 0 ]
