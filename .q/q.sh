set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52236728720 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
one() { local t=$1 k=$2 n=$3; WEBKIT_PLANTED=$n WALK_KINDS=$k bash $h/walktest.sh $w/walktest $w/d-$t-$k-$n $t > $w/$t-$k-$n.txt 2>&1; }
show() { local t=$1 k=$2 n=$3 what=$4; echo "== $t $k $n"; cut -c1-260 $w/$t-$k-$n.txt | head -14; grep -aE "$what" $w/d-$t-$k-$n/$t-$k.out | cut -c1-300 | uniq -c | tail -n 12; grep -a note- $w/d-$t-$k-$n/server.log | tr '\n' ' ' | cut -c1-900; echo; }
one works-quietly kept 0 & one works-quietly kept 115 & one works-quietly fresh 115 & one works kept 115 & wait
for r in "works-quietly kept 0" "works-quietly kept 115" "works-quietly fresh 115" "works kept 115"; do set -- $r; echo "== $r"; f=$w/d-$1-$2-$3/$1-$2.out; grep -aE '^PROCESS|^WALK' $f | cut -c1-110; grep -avE '^PROCESS|^WALK|Fontconfig' $f | cut -c1-200 | tail -n 6; done
echo ALLDONE
