set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52203056059 -R apology-is-policy/thylacine -n native-program -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
b=$w/boosty
python3 -u $h/windowserve.py $h > server.out 2> server.err & 
for i in $(seq 100); do port=$(sed -nE 's/^port ([0-9]+)$/\1/p' server.out); [ -z "$port" ] || break; sleep .1; done
evil=http://evil.localhost:$port bank=http://bank.localhost:$port; export BANK_PORT=:$port; out=$w
mkdir marks; curl -s "$evil/marks?file://$out/marks/b.html" > marks/marks.html; echo '<!doctype html><title>the marked page</title>' > marks/b.html
cat marks/marks.html | head -c 700; echo
try() { # NAME COLOR ARGS..: steps on stdin
    local n=$1; shift; mkdir -p home-$n; HOME=$w/home-$n timeout 60 $b "$@" > $n.out 2> $n.err; echo "== $n (${BOOSTY_PLANTED-none}) rc $?: $(grep -E 'waited|wrong' $n.out | head -n 2 | cut -c1-200 | tr '\n' ';')"
}
for p in none 174; do [ $p = none ] && unset BOOSTY_PLANTED || export BOOSTY_PLANTED=$p
try web-$p "$evil/marks?$bank/second.html" "$bank/second.html" <<'STEPS' &
key 3 50 2
title the second page
sleep 1000
key 2 49 2
title marks evil.localhost second.html
color 600 500 7f3c0a
STEPS
try web-later-$p "$evil/marks?$bank/second.html" <<STEPS &
title marks evil.localhost second.html
color 600 500 3b5fa0
key 20 20 2
title New page
type $bank/second.html
key 28 13 0
title the second page
sleep 1000
key 2 49 2
title marks evil.localhost second.html
color 600 500 7f3c0a
STEPS
try local-$p "file://$out/marks/marks.html" "$evil/marks?file://$out/marks/b.html" <<'STEPS' &
key 2 49 2
title marks here b.html
click 600 400
title the marked page
sleep 1000
key 3 50 2
title marks evil.localhost b.html
color 600 500 7f3c0a
STEPS
try reload-$p "file://$out/marks/marks.html" "$evil/marks?file://$out/marks/b.html" <<'STEPS' &
key 2 49 2
title marks here b.html
click 600 400
title the marked page
sleep 1000
key 3 50 2
title marks evil.localhost b.html
key 19 18 2
sleep 1000
title marks evil.localhost b.html
color 600 500 7f3c0a
STEPS
try direct-$p "file://$out/marks/b.html" "$evil/marks?file://$out/marks/b.html" <<'STEPS' &
key 2 49 2
title the marked page
sleep 1000
key 3 50 2
title marks evil.localhost b.html
key 19 18 2
sleep 1000
color 600 500 7f3c0a
STEPS
wait $(jobs -p | tail -n +2)
done
echo ALLDONE
