set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52184639949 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
cat $h/head.sh > $h/one.sh
cat >> $h/one.sh <<'INNER'
other=${web/localhost/127.0.0.1}
case $NAME in
same-*) set -- "open=$web/once-cr.html" "open=$web/w.html" "js!=location.replace('$web/late-v.html')" 'later!=300' back 'later=1500' ;;
cross-*) set -- "open=$other/once-cr.html" "open=$web/w.html" "js!=location.replace('$web/late-v.html')" 'later!=300' back 'later=1500' ;;
slow-*) set -- "open=$other/once-cr-slow.html" "open=$web/w.html" "js!=location.replace('$web/late-v.html')" 'later!=300' 'back!=' 'later!=1200' 'js=document.title' stop ;;
sames-*) set -- "open=$web/once-cr-slow.html" "open=$web/w.html" "js!=location.replace('$web/late-v.html')" 'later!=300' 'back!=' 'later!=1200' 'js=document.title' stop ;;
esac
timeout 60 $b --fresh "$@" > out.txt 2>&1; echo "== $NAME rc $?"; grep -E '^WALK|^NOTE|^TOLD|rror' out.txt | grep -v Fontconfig | cut -c1-230 | uniq -c | head -20; grep -E 'GET' server.log | tail -n 6 | cut -c1-160
INNER
sed -i 's,here=$(cd "$(dirname "$0")" && pwd),here='"$h," $h/one.sh
walk() { export NAME=$1; bash $h/one.sh $w/walktest $w/$1 2>&1 | grep -v 'WALK END'; }
for v in same cross slow sames; do
  unset WEBKIT_PLANTED; walk $v-none & 
  (export WEBKIT_PLANTED=80; walk $v-80) &
  (export WEBKIT_PLANTED=65; walk $v-65) &
  wait
done
echo ALLDONE
