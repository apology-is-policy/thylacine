set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52214192135 -R apology-is-policy/thylacine -n native-program -D prog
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
own() { # NAME CODE BANK ACT...
    local n=$1 code=$2 url=$3; shift 3
    { printf '%s\n' "title form" "click 100 77" "title answer"
      for i in one two three four; do printf '%s\n' "key 38 12 2" "type evil.localhost:$port/page?$i,0" "key 28 13 0" "title $i"; done
      printf '%s\n' "key 38 12 2" "type evil.localhost:$port/act?$code" "key 28 13 0" "title ready"
      [ -z "$url" ] || printf '%s\n' "key 38 12 2" "type bank.localhost:$port/$url" "key 28 13 0" "sleep 300"; printf '%s\n' "$@"; } | try own-$n "$evil/form"
}
L="setTimeout(()=>document.title='here_'+history.length,700)"
own asks5 "history.go(-5)" '' "click 600 300" "asks This page was the answer to a form..." &
own title5 "history.go(-5);$L" '' "click 600 300" "title nothing" &
own title4 "history.go(-4);$L" '' "click 600 300" "title nothing" &
own title6 "history.go(-6);$L" '' "click 600 300" "title nothing" &
wait $(jobs -p | tail -n 4)
own bank5 "history.go(-5)" 'half?1,3000' "click 600 300" "asks This page was the answer to a form..." &
own bank4 "history.go(-4);$L" 'half?1,9000' "click 600 300" "sleep 1500" "title nothing" &
own banknone "$L" 'half?1,9000' "click 600 300" "sleep 1500" "title here_7" &
own bank5late "history.go(-5);$L" 'half?1,9000' "click 600 300" "sleep 1500" "title here_7" &
wait $(jobs -p | tail -n 4)
own click600 "document.title='clicked'" 'half?1,9000' "click 600 300" "title clicked" &
own line5 "history.go(-5)" 'half?1,9000' "click 600 300" "sleep 700" "line nothing" &
own load5 "history.go(-5)" 'half?1,9000' "click 600 300" "sleep 700" "loading 7" &
wait $(jobs -p | tail -n 3)
grep -E '/half|/never|/form|/answer' server.err | tail -n 40 | cut -c1-120
echo Q END; pkill -f windowserve.py; exit 0
