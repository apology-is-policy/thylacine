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
form notice $bank/got?31 "notice The engine did not load it (its error 101)." &
form notice-any $bank/got?32 "sleep 700" "notice nothing" &
cat > made.html <<'H'
<!doctype html><meta charset="utf-8"><title>made</title><body style="margin:0"><form method="post" enctype="multipart/form-data"><input id="f" name="file" type="file"><input type="submit" style="position:absolute;left:0;top:100px;width:640px;height:300px"></form>
<script>document.forms[0].action = WHERE; const d = new DataTransfer; d.items.add(new File(['words made here'], 'made.txt')); f.files = d.files; document.title = 'has ' + f.files.length;</script>
H
for n in own-same own-other own-local; do mkdir -p home-$n; done
sed "s|WHERE|'$bank/got?33'|" made.html > home-own-local/made.html; sed "s|WHERE|'/got?34'|" made.html > $h/same.html; sed "s|WHERE|'$bank/got?35'|" made.html > $h/other.html
made() { printf '%s\n' "title has 1" "click 600 300" "title got 1 made.txt words made here"; }
made | try own-local "file://$w/home-own-local/made.html" & made | try own-same "$evil/same.html" & 
wait $(jobs -p | tail -n 4)
made | try own-other "$evil/other.html" &
printf '%s\n' "title has 1" "click 600 300" "sleep 700" "notice nothing" | HOME= try own-local-says "file://$w/home-own-local/made.html" &
wait $(jobs -p | tail -n 2)
grep -oE '"notice[^"]*"|tell.*' *.out | head -5
grep -E 'POST|half' server.err | awk '{print $6,$7,$9}' | sort | uniq -c | cut -c1-140
echo Q END; pkill -f windowserve.py; exit 0
