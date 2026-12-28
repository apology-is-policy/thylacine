set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52222634767 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
one() { local t=$1 k=$2 n=$3; WEBKIT_PLANTED=$n WALK_KINDS=$k bash $h/walktest.sh $w/walktest $w/d-$t-$k-$n $t > $w/$t-$k-$n.txt 2>&1; }
show() { local t=$1 k=$2 n=$3 what=$4; echo "== $t $k $n"; cut -c1-260 $w/$t-$k-$n.txt | head -14; grep -aE "$what" $w/d-$t-$k-$n/$t-$k.out | cut -c1-300 | uniq -c | tail -n 12; grep -a note- $w/d-$t-$k-$n/server.log | tr '\n' ' ' | cut -c1-900; echo; }
one meddles kept 0 & one meddles kept 118 & one speaks kept 0 & one speaks kept 118 & wait
one finishes kept 0 & one finishes kept 119 & one crosses-over kept 0 & one crosses-over kept 112 & wait
one says-start-site kept 0 & one says-start-site kept 109 & one fills kept 0 & one fills kept 124 & wait
one says-sent-on-site kept 0 & one says-moved-site kept 0 & one fills-website kept 0 & one fills-website kept 124 & wait
for t in meddles speaks; do for n in 0 118; do show $t kept $n '^WALK|^NOTE'; done; done
for n in 0 119; do show finishes kept $n '^WALK|^NOTE'; done
for n in 0 112; do show crosses-over kept $n '^WALK|^NOTE'; done
for n in 0 109; do show says-start-site kept $n '^WALK|^NOTE'; done
for t in fills fills-website; do for n in 0 124; do show $t kept $n '^WALK'; done; done
show says-sent-on-site kept 0 '^WALK'; show says-moved-site kept 0 '^WALK'
echo ALLDONE
