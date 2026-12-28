set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52191129621 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
for v in stores stores-frames joins; do (WALK_KINDS=kept bash $h/walktest.sh $w/walktest $w/d-$v $v > $w/$v.txt 2>&1) & done; wait
for v in stores stores-frames joins; do echo "== $v"; cut -c1-260 $w/$v.txt | head -40; grep -E '^WALK' $w/d-$v/$v-kept.out | cut -c1-230; done
echo ALLDONE
