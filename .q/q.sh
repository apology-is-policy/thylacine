set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52200421598 -R apology-is-policy/thylacine -n native-program -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
b=$w/boosty
python3 -u $h/windowserve.py $h > server.out 2> server.err &
for i in $(seq 100); do port=$(sed -nE 's/^port ([0-9]+)$/\1/p' server.out); [ -z "$port" ] || break; sleep .1; done
evil=http://evil.localhost:$port bank=http://bank.localhost:$port; export BANK_PORT=:$port; echo "port $port"
try() { # NAME ARGS..: steps on stdin
    local n=$1; shift; mkdir -p home-$n; HOME=$w/home-$n timeout 60 $b "$@" > $n.out 2> $n.err; echo "== $n rc $?: $(grep -E 'waited|wrong|paper' $n.out | cut -c1-260 | tr '\n' ';') $(grep -v Fontconfig $n.err | tail -n 3 | cut -c1-200 | tr '\n' ';')"
}
one_far() { local n=$1; try far-$n "$evil/second.html" <<STEPS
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
shot far-$n.png
STEPS
}
own() { # NAME CODE URL ACT...
    local n=$1 code=$2 url=$3; shift 3
    { printf '%s\n' "title form" "click 100 77" "title answer" "key 38 12 2" "type evil.localhost:$port/act?$code" "key 28 13 0" "title ready"; [ -z "$url" ] || printf '%s\n' "key 38 12 2" "type bank.localhost:$port/$url" "key 28 13 0" "sleep 300"; printf '%s\n' "$@"; } | try own-$n "$evil/form"
}
for k in 1 2 3 4 5 6; do for j in 1 2 3 4; do one_far $k$j & done; wait $(jobs -p | tail -n 4); done
own line 'history.back()' 'half?1,3000' "line nothing" &
own click 'history.back()' '' "click 600 300" "asks This page was the answer to a form..." &
own never 'history.back()' never "click 600 300" "asks This page was the answer to a form..." &
own title "document.title='clicked'" never "click 600 300" "title clicked" &
wait $(jobs -p | tail -n 4)
own half1 'history.back()' 'half?1,3000' "click 600 300" "asks This page was the answer to a form..." &
own half2 'history.back()' 'half?1,3000' "click 600 300" "asks This page was the answer to a form..." &
own halftitle "document.title='clicked'" 'half?1,3000' "click 600 300" "title clicked" &
own halfline "document.title='clicked'" 'half?1,3000' "title nothing" &
wait $(jobs -p | tail -n 4)
grep -c . server.err; grep -E '/half|/never|/form|/answer' server.err | tail -n 30 | cut -c1-120
echo Q END; pkill -f windowserve.py; exit 0
