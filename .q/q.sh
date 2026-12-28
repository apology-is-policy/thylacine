set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52230979284 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
one() { local t=$1 k=$2 n=$3; WEBKIT_PLANTED=$n WALK_KINDS=$k bash $h/walktest.sh $w/walktest $w/d-$t-$k-$n $t > $w/$t-$k-$n.txt 2>&1; }
show() { local t=$1 k=$2 n=$3 what=$4; echo "== $t $k $n"; cut -c1-260 $w/$t-$k-$n.txt | head -14; grep -aE "$what" $w/d-$t-$k-$n/$t-$k.out | cut -c1-300 | uniq -c | tail -n 12; grep -a note- $w/d-$t-$k-$n/server.log | tr '\n' ' ' | cut -c1-900; echo; }
one works-quietly kept 0 & one works-quietly kept 115 & one works-quietly kept 116 & one works kept 115 & wait
for n in 0 115 116; do show works-quietly kept $n '^WALK|workers|note-|ervice'; done; show works kept 115 '^WALK|workers'
for n in 0 115; do echo "== server $n"; grep -aE 'own.js|/other|/own' $w/d-works-quietly-kept-$n/server.log | cut -c1-160 | tail -n 8; ls $w/d-works-quietly-kept-$n | tr '\n' ' '; done
echo ALLDONE
