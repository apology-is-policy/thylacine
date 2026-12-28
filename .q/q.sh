set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52236728720 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0

one() { local t=$1 k=$2 n=$3; WEBKIT_PLANTED=$n WALK_KINDS=$k bash $h/walktest.sh $w/walktest $w/d-$t-$k-$n $t > $w/$t-$k-$n.txt 2>&1; }
list="works-quietly:kept:0 works-quietly:fresh:0 works-quietly:kept:115 works-quietly:fresh:115 works-quietly:kept:116 works:kept:0 works:kept:116 works:kept:115"
for r in $list; do one ${r//:/ } & done; wait
for r in $list; do set -- ${r//:/ }; echo "== $r"; f=$w/d-$1-$2-$3/$1-$2.out; grep -aE '^PROCESS|^WALK' $f | cut -c1-110 | head -8; grep -avE '^(PROCESS|WALK|NOTE)' $f | tail -n 3 | cut -c1-200; tail -n 4 $w/$1-$2-$3.txt | cut -c1-220; done
echo ALLDONE
