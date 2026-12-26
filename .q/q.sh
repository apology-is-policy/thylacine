set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52015613985 -R apology-is-policy/thylacine -n native-planted -D prog; for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x pagepaint walktest; ls -la | cut -c1-100
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
mkdir g; cp $h/taken.html $h/walktest.sh $h/takenserve.py $h/plant.py g/
s=$(date +%s); WALK_KINDS=kept bash g/walktest.sh $w/walktest $w/none > none.txt 2>&1; echo "took $(( $(date +%s) - s ))s"; cut -c1-230 none.txt
one() { WALK_KINDS=kept WEBKIT_PLANTED=$1 bash g/walktest.sh $w/walktest $w/p$1-$2 $2 > p$1-$2.txt 2>&1; echo "--- $1 $2"; grep -v 'WALK END' p$1-$2.txt | cut -c1-200; }
export -f one; export w
python3 g/plant.py --list | sed -n 's/^\([0-9]*\) walk:\([a-z-]*\) .*/\1 \2/p' > list; wc -l list
xargs -P 4 -L 1 bash -c 'one $0 $1' < list
