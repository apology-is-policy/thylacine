set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52224890000 -R apology-is-policy/thylacine -n native-program -D prog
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
own() { # NAME CODE BANK STEP...: the page runs CODE on a click, then its user types BANK
    local n=$1 code=$2 url=$3; shift 3
    { printf '%s\n' "title form" "click 100 77" "title answer"
      for i in one two three four; do printf '%s\n' "key 38 12 2" "type evil.localhost:$port/page?$i,0" "key 28 13 0" "title $i"; done
      printf '%s\n' "key 38 12 2" "type evil.localhost:$port/act?$code" "key 28 13 0" "title ready" "click 600 300"
      [ -z "$url" ] || printf '%s\n' "key 38 12 2" "type bank.localhost:$port/$url" "key 28 13 0"; printf '%s\n' "$@"; } | try own-$n "$evil/form"
}
A="setTimeout(()=>document.title='after_'+history.length+location.pathname,1200)"
own control "setTimeout(()=>history.go(-5),2500)" '' "asks This page was the answer to a form..." &
own mark "setTimeout(()=>document.title='went',2500)" 'half?1,9000' "title went" &
own five "setTimeout(()=>{history.go(-5);$A},2500)" 'half?1,9000' "sleep 5000" "title nothing" &
own four "setTimeout(()=>{history.go(-4);$A},2500)" 'half?1,9000' "sleep 5000" "title nothing" &
wait $(jobs -p | tail -n 4)
own one "setTimeout(()=>{history.go(-1);$A},2500)" 'half?1,9000' "sleep 5000" "title nothing" &
own place "setTimeout(()=>{location='/page?left,0';$A},2500)" 'half?1,9000' "sleep 5000" "title nothing" &
own lines "setTimeout(()=>{history.go(-5);$A},2500)" 'half?1,9000' "sleep 5000" "line nothing" &
own early "setTimeout(()=>{history.go(-5);$A},400)" 'half?1,9000' "sleep 5000" "title nothing" &
wait $(jobs -p | tail -n 4)
grep -E '/half|/form|/answer|/act|/page' server.err | awk '{print $6,$7,$9}' | sort | uniq -c | tail -n 40 | cut -c1-140
echo Q END; pkill -f windowserve.py; exit 0
