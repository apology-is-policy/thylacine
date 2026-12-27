set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52057323716 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
unset WEBKIT_PLANTED
bash $h/walktest.sh $w/walktest $w/none takes names > none.txt 2>&1; echo "== unplanted"; grep -E '^WALK|^        is|^    wanted' none.txt | cut -c1-230 | head -n 40
all="43:takes 44:takes 44:names 28:childs"
for x in $all; do n=${x%:*} r=${x#*:}; ( WEBKIT_PLANTED=$n bash $h/walktest.sh $w/walktest $w/p$n-$r $r > p$n-$r.txt 2>&1 ) & done; wait
short() { grep -vE 'Fontconfig|^$' "$1" | sed -E "s#$w/[a-zA-Z0-9_-]*##g; s#http://localhost:[0-9]*#web#g; s#p{9,}#pp#g; s#(&|%26)(port|to|from|document|frame|ids|child|blob)=[^ ]*##g" | grep -vE '^NOTE process 3 writes' | uniq | cut -c1-200 | head -n $2; }
for x in $all; do n=${x%:*} r=${x#*:}; echo "=== $n $r: $(grep -E "^WALK (ok|RED) " p$n-$r.txt | tr '\n' ';')"; grep -E '^        is' p$n-$r.txt | cut -c1-220 | head -n 4; done
echo "--- unplanted takes fresh"; short none/takes-fresh.out 30; echo "--- 44 fresh"; short p44-takes/takes-fresh.out 20; for k in kept fresh; do grep -h -oE "waited [0-9]+" none/takes-$k.out | sort -u; done
echo ALLDONE
