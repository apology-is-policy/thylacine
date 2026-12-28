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
    local n=$1; shift; mkdir -p home-$n; HOME=$w/home-$n timeout 40 $b "$@" > $n.out 2> $n.err; echo "== $n rc $?: $(grep -E 'waited|wrong|paper' $n.out | cut -c1-260 | tr '\n' ';') $(grep -v Fontconfig $n.err | tail -n 3 | cut -c1-200 | tr '\n' ';')"
}
for t in far:bank.localhost:zip near:evil.localhost:zip far-file:bank.localhost:file?x.bin near-file:evil.localhost:file?x.bin; do IFS=: read n host path <<< "$t"
try refuses-$n "$evil/second.html" <<STEPS &
title the second page
key 38 12 2
type $host:$port/$path
key 28 13 0
asks $host gives you a file...
STEPS
done
try again "$evil/second.html" <<STEPS &
title the second page
key 38 12 2
type bank.localhost:$port/zip
key 28 13 0
sleep 1500
notice nothing
STEPS
try state "$evil/second.html" <<STEPS &
title the second page
key 38 12 2
type bank.localhost:$port/zip
key 28 13 0
sleep 1500
line nothing
STEPS
try trouble "$evil/second.html" <<STEPS &
title the second page
key 38 12 2
type bank.localhost:$port/zip
key 28 13 0
sleep 1500
trouble nothing
STEPS
wait %2 %3 %4 %5 %6 %7 %8
try own "$evil/form" <<STEPS &
title form
click 100 77
title answer
key 38 12 2
type evil.localhost:$port/act?history.back()
key 28 13 0
title ready
key 38 12 2
type bank.localhost:$port/half?1,3000
key 28 13 0
sleep 300
line nothing
STEPS
try own-click "$evil/form" <<STEPS &
title form
click 100 77
title answer
key 38 12 2
type evil.localhost:$port/act?history.back()
key 28 13 0
title ready
click 600 300
asks This page was the answer to a form...
STEPS
try own-both "$evil/form" <<STEPS &
title form
click 100 77
title answer
key 38 12 2
type evil.localhost:$port/act?history.back()
key 28 13 0
title ready
key 38 12 2
type bank.localhost:$port/never
key 28 13 0
sleep 300
click 600 300
asks This page was the answer to a form...
STEPS
try own-title "$evil/form" <<STEPS &
title form
click 100 77
title answer
key 38 12 2
type evil.localhost:$port/act?document.title='clicked'
key 28 13 0
title ready
key 38 12 2
type bank.localhost:$port/never
key 28 13 0
sleep 300
click 600 300
title clicked
STEPS
wait %9 %10 %11 %12 2>/dev/null; sleep 12
grep -v ' 200 ' server.err | tail -n 12 | cut -c1-160
echo Q END; pkill -f windowserve.py; exit 0
