set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52025645643 -R apology-is-policy/thylacine -n native-planted -D prog; mkdir win
for f in $(find prog win -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x pagepaint walktest; ls -la | cut -c20-120
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
mkdir g; cp $h/taken.html $h/walktest.sh $h/takenserve.py $h/plant.py g/
bash g/walktest.sh $w/walktest $w/none plain hears hears-own lends childs chooses tells > none.txt 2>&1; cut -c1-230 none.txt
bash g/walktest.sh $w/walktest $w/none clears childs > none.txt 2>&1; cut -c1-260 none.txt
WEBKIT_PLANTED=28 bash g/walktest.sh $w/walktest $w/p28 childs > p28.txt 2>&1
for f in none.txt p28.txt; do echo "--- $f"; cut -c1-300 $f; d=${f%.txt}; for o in $d/childs*.out $d/clears*.out; do [ -f $o ] || continue; echo "   = $o"; grep -aE '^WALK|MESSAGE|terminat' $o | cut -c1-230; done; done
