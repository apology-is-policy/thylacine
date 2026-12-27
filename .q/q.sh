set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52032404826 -R apology-is-policy/thylacine -n native-planted -D prog; mkdir win
for f in $(find prog win -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x pagepaint walktest; ls -la | cut -c20-120
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
mkdir g; cp $h/taken.html $h/walktest.sh $h/takenserve.py $h/plant.py g/
bash g/walktest.sh $w/walktest $w/none lends > none.txt 2>&1
WEBKIT_PLANTED=42 bash g/walktest.sh $w/walktest $w/p42 lends > p42.txt 2>&1
WEBKIT_PLANTED=17 bash g/walktest.sh $w/walktest $w/p17 lends > p17.txt 2>&1
for f in none.txt p42.txt p17.txt; do echo "--- $f"; cut -c1-400 $f; done; for o in none/lends*.out p42/lends*.out; do echo "   = $o"; grep -aE '^WALK|MESSAGE|terminat|invalid' $o | cut -c1-260; done
