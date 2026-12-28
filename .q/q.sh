set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52191129621 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
cat $h/head.sh > $h/one.sh
cat >> $h/one.sh <<'INNER'
other=${web/localhost/127.0.0.1}
go() { set -- "open=$web/w.html" "open=$other/late-f.html" back 'forward!=' "later!=$1" "js!=location.hash = 'x'" 'later!=150' 'js=0' 'later!=2500' 'js=0' back; [ -z "$ALONE" ] || set -- "$1" "$2" back "js=location.hash = 'x'" 'js=0' back; timeout 60 $b --fresh "$@" > out.txt 2>&1; }
ALONE=
case $NAME in
at-0*) go 0;; at-1*) go 100;; at-2*) go 200;; at-4*) go 400;; alone-*) ALONE=1; go 0;;
crosses-*) timeout 60 $b --fresh "open=$web/once-cr.html" "open=$web/w.html" "js!=location.replace('$web/late-v.html')" 'later!=300' 'back!=' 'later!=3000' 'js=0' > out.txt 2>&1;;
esac
echo "== $NAME rc $?"; grep -E '^WALK|^NOTE|^TOLD|rror' out.txt | grep -v Fontconfig | cut -c1-230 | uniq -c | head -40; grep -E 'GET' server.log | tail -n 6 | cut -c1-160
INNER
sed -i 's,here=$(cd "$(dirname "$0")" && pwd),here='"$h," $h/one.sh
walk() { export NAME=$1; bash $h/one.sh $w/walktest $w/$1 2>&1 | grep -v 'WALK END'; }
for v in at-0 at-1 at-2 at-4; do walk $v-none & done; wait
walk alone-none & walk crosses-none & (export WEBKIT_PLANTED=82; walk at-2-82) & (export WEBKIT_PLANTED=80; walk crosses-80) & wait
echo ALLDONE
