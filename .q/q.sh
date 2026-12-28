set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52191129621 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
cat $h/head.sh > $h/one.sh
cat >> $h/one.sh <<'INNER'
other=${web/localhost/127.0.0.1}
go() { timeout 90 $b --fresh "$@" > out.txt 2>&1; }
case $NAME in
drops-*) go "open=$web/w.html" "open=$other/late-f.html" back 'forward!=' 'later!=200' "js!=location.hash = 'x'" 'later!=2500' 'js=0' back forward;;
cross-*) go "open=$web/a1.html" "open=$web/w.html" "js!=location.replace('$other/late-v.html')" 'later!=200' 'back!=' 'later!=3000' 'js=0' back forward;;
early-*) go "open=$web/a1.html" "open=$web/w.html" "js!=location.replace('$other/late-v.html')" 'later!=50' 'back!=' 'later!=3000' 'js=0' back forward;;
other-*) go "open=$other/a1.html" "open=$web/w.html" "js!=location.replace('$other/late-v.html')" 'later!=200' 'back!=' 'later!=3000' 'js=0' back forward;;
esac
echo "== $NAME rc $?"; grep -E '^WALK|^NOTE|^TOLD|rror' out.txt | grep -v Fontconfig | cut -c1-230 | uniq -c | head -40; grep -E 'GET' server.log | tail -n 6 | cut -c1-160
INNER
sed -i 's,here=$(cd "$(dirname "$0")" && pwd),here='"$h," $h/one.sh
walk() { export NAME=$1; bash $h/one.sh $w/walktest $w/$1 2>&1 | grep -v 'WALK END'; }
p() { (export WEBKIT_PLANTED=$1; walk $2-$1); }
for v in drops cross early other; do walk $v-none & done; wait
p 82 drops & p 80 cross & p 81 cross & wait; p 80 early & p 80 other & p 81 other & wait
echo ALLDONE
