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
try() { # NAME ARGS..: steps on stdin
    local n=$1; shift; mkdir -p home-$n; printf 'words of mine' > home-$n/notes.txt; HOME=$w/home-$n timeout 75 $b "$@" > $n.out 2> $n.err; echo "== $n rc $?: $(grep -E 'waited|wrong|paper' $n.out | cut -c1-330 | tr '\n' ';') $(grep -v Fontconfig $n.err | tail -n 3 | cut -c1-260 | tr '\n' ';')"
}
form() { # NAME WHERE STEP...: a file is chosen and sent to WHERE
    local n=$1 to=$2; shift 2
    printf '%s\n' "title sends" "click 100 77" "asks evil.localhost wants a file of yours..." "type no" "key 15 9 0" "sleep 700" "key 28 13 0" "title has notes.txt" "click 600 300" "$@" | try $n "$evil/sends?$to"
}
G="title got 1 notes.txt words of mine" G2="title got 2 notes.txt words of mine"; R="key 19 18 2"; Q="asks This page was the answer to a form..."
Y=("sleep 700" "key 28 13 0"); others='sh n=0; for p in $(pgrep -P $BROWSER -f "^WebKitWebProcess "); do [ $p = $PAGE ] || { kill -9 $p && n=1; }; done; [ $n = 1 ]'
go() { printf '%s\n' "key 38 12 2" "type $1" "key 28 13 0"; }
mapfile -t away < <(go "bank.localhost:$port/page?away,0"); mapfile -t near < <(go "evil.localhost:$port/page?near,0"); mapfile -t half < <(go "bank.localhost:$port/half?1,6000")
form same /got "$G" & form other $bank/got "$G" &
form again /got "$G" "$R" "$Q" "${Y[@]}" "$G2" &
form killed /got "$G" 'sh kill -9 $PAGE' "sleep 500" "$R" "$Q" "${Y[@]}" "$G2" &
wait $(jobs -p | tail -n 4)
form killed-says /got "$G" 'sh kill -9 $PAGE' "sleep 500" "$R" "sleep 4000" "trouble nothing" &
form other-says $bank/got "sleep 4000" "trouble nothing" &
form back /got "$G" "${away[@]}" "title away" "$others" "sleep 500" "key 105 0 4" "$Q" "${Y[@]}" "$G2" &
form back-says /got "$G" "${away[@]}" "title away" "$others" "sleep 500" "key 105 0 4" "sleep 4000" "trouble nothing" &
wait $(jobs -p | tail -n 4)
form back-line /got "$G" "${away[@]}" "title away" "$others" "sleep 500" "key 105 0 4" "sleep 4000" "line nothing" &
form near /got "$G" "${near[@]}" "title near" 'sh kill -9 $PAGE' "sleep 500" "key 105 0 4" "$Q" "${Y[@]}" "$G2" &
printf '%s\n' "title sends" "click 600 300" "title got 1 nothing" "${half[@]}" "line http://|bank.localhost|:$port/half?1,6000|none|asked" "$Q" "sleep 700" "key 1 27 0" "asks" "line http://|bank.localhost|:$port/half?1,6000|none|asked" "sleep 4000" "line http://|bank.localhost|:$port/half?1,6000|open|here" | try reloads "$evil/sends?/got?setTimeout(()=>location.reload(),2500)" &
printf '%s\n' "title sends" "click 600 300" "title got 1 nothing" "sleep 100" 'sh kill -9 $PAGE' "sleep 500" "$R" "$Q" "${Y[@]}" "title got 2 nothing" | try plain "$evil/sends?/got" &
wait $(jobs -p | tail -n 4)
grep -E 'POST|half' server.err | awk '{print $6,$7,$9}' | sort | uniq -c | cut -c1-140
echo Q END; pkill -f windowserve.py; exit 0
