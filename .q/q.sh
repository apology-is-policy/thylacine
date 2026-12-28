set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52199249796 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
one() { local t=$1 k=$2 n=$3; WEBKIT_PLANTED=$n WALK_KINDS=$k bash $h/walktest.sh $w/walktest $w/d-$t-$k-$n $t > $w/$t-$k-$n.txt 2>&1; }
show() { local t=$1 k=$2 n=$3 what=$4; echo "== $t $k $n"; cut -c1-260 $w/$t-$k-$n.txt | head -14; grep -E "$what" $w/d-$t-$k-$n/$t-$k.out | cut -c1-260 | uniq -c | tail -n 40; }
one writes-on fresh 0 & one writes-on fresh 97 & one goes-out kept 94 & one goes-out stored 95 & wait
one goes-out kept 95 & one goes-out kept 0 & one fails kept 0 & one fails kept 90 & wait
one says-blob kept 0 & one says-blob kept 98 & one lends-late kept 0 & one lends-late fresh 0 & wait
one copies kept 0 & one copies kept 83 & one copies kept 84 & one copies kept 85 & wait
one copies kept 86 & one copies kept 87 & one drops fresh 0 & one drops fresh 82 & wait
show writes-on fresh 0 '^WALK|^NOTE|^TOLD'; show writes-on fresh 97 '^WALK'
for n in 0 94 95; do show goes-out kept $n '^TOLD'; done; show goes-out stored 95 '^TOLD'
for n in 0 90; do show fails kept $n '^WALK|^TOLD'; done
for n in 0 98; do show says-blob kept $n '^WALK|^TOLD'; done
show lends-late kept 0 '^WALK|^NOTE|^TOLD'; show lends-late fresh 0 '^WALK'
for n in 0 83 84 85 86 87; do show copies kept $n '^WALK'; done
for n in 0 82; do show drops fresh $n '^WALK'; done
echo ALLDONE
