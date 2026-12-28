set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52208397721 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
one() { local t=$1 k=$2 n=$3; WEBKIT_PLANTED=$n WALK_KINDS=$k bash $h/walktest.sh $w/walktest $w/d-$t-$k-$n $t > $w/$t-$k-$n.txt 2>&1; }
show() { local t=$1 k=$2 n=$3 what=$4; echo "== $t $k $n"; cut -c1-260 $w/$t-$k-$n.txt | head -14; grep -aE "$what" $w/d-$t-$k-$n/$t-$k.out | cut -c1-300 | uniq -c | tail -n 40; }
one poses kept 0 & one poses kept 110 & one poses fresh 0 & one poses fresh 110 & wait
one pries kept 0 & one pries kept 107 & one pries-locally kept 0 & one pries-locally kept 107 & wait
one embeds kept 0 & one embeds kept 108 & one embeds-locally kept 0 & one embeds-locally kept 108 & wait
one fails kept 0 & one fails kept 90 & one listens kept 0 & one listens-locally kept 0 & wait
one stores-frames kept 106 & one stores-framed kept 0 & one says-part-site kept 0 & one says-open-site kept 0 & wait
for k in kept fresh; do for n in 0 110; do show poses $k $n '^WALK|^NOTE|^TOLD'; done; done
for t in pries pries-locally; do for n in 0 107; do show $t kept $n '^WALK'; done; done
for t in embeds embeds-locally; do for n in 0 108; do show $t kept $n '^WALK'; done; done
for n in 0 90; do show fails kept $n '^WALK|^TOLD'; done
show listens kept 0 '^WALK|^TOLD'; show listens-locally kept 0 '^WALK|^TOLD'
show stores-frames kept 106 '^WALK'; show stores-framed kept 0 '^WALK'; show says-part-site kept 0 '^WALK'; show says-open-site kept 0 '^WALK'
echo ALLDONE
