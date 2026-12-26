set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52020475676 -R apology-is-policy/thylacine -n native-planted -D prog; for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x pagepaint walktest
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
mkdir g; cp $h/taken.html $h/walktest.sh $h/takenserve.py $h/plant.py g/
python3 - <<'PY'
p='g/walktest.sh'; t=open(p).read(); a="# The network's process says that a service worker"; assert t.count(a)==1
t=t.replace(a,r'''run state <<STEPS
open=$L?frames => x
js=document.title='A '+JSON.stringify(history.state)+history.length => x
js=history.replaceState({was:7},'',location.href);document.title='B '+JSON.stringify(history.state) => x
open=$web/w.html => x
back => x
js=document.title='C '+JSON.stringify(history.state)+document.querySelectorAll('iframe').length+last => x
STEPS
run state2 <<STEPS
open=file://$one/a.html => x
js=const f=document.createElement('iframe');f.src='sub/c.html';document.body.append(f);f.onload=()=>{history.replaceState({was:7},'',location.href);document.title='B '+JSON.stringify(history.state)} => x
open=$web/w.html => x
back => x
js=document.title='C '+JSON.stringify(history.state)+document.querySelectorAll('iframe').length => x
STEPS
'''+a); open(p,'w').write(t)
PY
s=$(date +%s); bash g/walktest.sh $w/walktest $w/none hears hears-own chooses lends state state2 > none.txt 2>&1; echo "took $(( $(date +%s) - s ))s"; cut -c1-230 none.txt
one() { WALK_KINDS=${3:-kept} WEBKIT_PLANTED=$1 bash g/walktest.sh $w/walktest $w/p$1-$2 $2 > p$1-$2.txt 2>&1; }; export -f one; export w
echo "== state per fault"; (for n in $(python3 g/plant.py --list | cut -d' ' -f1 | sort -un); do echo $n; done) | xargs -P 4 -I{} bash -c 'one {} state'
for f in $(ls p*-state.txt | sort -V); do echo "$f: $(grep -A2 "js=document.title='C" $f | tail -n 1 | cut -c1-150)"; done
echo "== the unseen"; for p in "15 hears" "10 rewrites" "12 redirects" "37 yields"; do set -- $p; one $1 $2 "kept fresh" & done; wait
for f in p15-hears p10-rewrites p12-redirects p37-yields; do echo "--- $f"; grep -v 'WALK END' $f.txt | cut -c1-200; for o in $f/*.out; do echo ". $o"; grep '^WALK' $o | sed 's/p\{20,\}/P/g' | cut -c1-170; done; done
