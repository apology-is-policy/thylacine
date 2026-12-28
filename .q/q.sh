set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52236728720 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
for v in same third; do mkdir -p $w/h-$v; cp $h/* $w/h-$v/; cp $h/taken-$v.html $w/h-$v/taken.html; done
one() { local v=$1 k=$2 n=$3; WEBKIT_PLANTED=$n WALK_KINDS=$k bash $w/h-$v/walktest.sh $w/walktest $w/d-$v-$k-$n works-quietly > $w/$v-$k-$n.txt 2>&1; }
for r in "same kept 115" "same kept 0" "third kept 115" "third fresh 115" "third kept 0"; do set -- $r; one $1 $2 $3 & done; wait
for r in "same kept 115" "same kept 0" "third kept 115" "third fresh 115" "third kept 0"; do set -- $r; echo "== $r"; f=$w/d-$1-$2-$3/works-quietly-$2.out; [ -f $f ] || ls $w/d-$1-$2-$3 | head -20; grep -aE '^PROCESS|^WALK' $f | cut -c1-900 | head -7; tail -n 3 $w/$1-$2-$3.txt | cut -c1-300; done
echo ALLDONE
