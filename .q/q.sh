set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52020475676 -R apology-is-policy/thylacine -n native-planted -D prog; gh run download 52021709619 -R apology-is-policy/thylacine -n native-program -D win
for f in $(find prog win -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x pagepaint walktest boosty; ls -la | cut -c20-120
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
mkdir g; cp $h/taken.html $h/walktest.sh $h/takenserve.py $h/plant.py g/
bash g/walktest.sh $w/walktest $w/none rewrites redirects yields inherits > none.txt 2>&1; cut -c1-230 none.txt
one() { WEBKIT_PLANTED=$1 bash g/walktest.sh $w/walktest $w/p$1-$2 $2 > p$1-$2.txt 2>&1; }
for p in "10 rewrites" "12 redirects" "37 yields" "38 inherits"; do set -- $p; one $1 $2 & done; wait
for f in p*.txt; do echo "--- $f"; cut -c1-260 $f; done
