set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52052825558 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
unset WEBKIT_PLANTED
bash $h/walktest.sh $w/walktest $w/none late childs tells names races lends lends-late weighs > none.txt 2>&1; echo "== unplanted"; grep -E '^WALK|^        is|^    wanted' none.txt | cut -c1-230 | head -n 40
all="26:late 28:childs 41:tells 43:names 43:lends-late 46:races 52:lends-late 54:weighs"
for x in $all; do n=${x%:*} r=${x#*:}; ( WEBKIT_PLANTED=$n bash $h/walktest.sh $w/walktest $w/p$n-$r $r > p$n-$r.txt 2>&1 ) & done; wait
short() { grep -vE 'Fontconfig|^$' "$1" | sed -E "s#$w/[a-zA-Z0-9_-]*##g; s#http://localhost:[0-9]*#web#g; s#p{9,}#pp#g; s#(&|%26)(port|to|from|document|frame|ids|child|blob)=[^ ]*##g" | grep -vE '^NOTE process 3 writes' | uniq | cut -c1-200 | head -n $2; }
for x in $all; do n=${x%:*} r=${x#*:}; echo "=== $n $r: $(grep -E "^WALK (ok|RED) " p$n-$r.txt | tr '\n' ';')"; grep -E '^        is' p$n-$r.txt | cut -c1-220 | head -n 4; done
for x in 28:childs 46:races 52:lends-late; do n=${x%:*} r=${x#*:}; for k in kept fresh; do f=p$n-$r/$r-$k.out; [ -f $f ] || continue; echo "--- $n $r $k"; short $f 16; done; done
echo ALLDONE
