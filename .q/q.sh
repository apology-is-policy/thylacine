set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52057323716 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
unset WEBKIT_PLANTED
for i in 1 2 3 4 5 6 7 8; do ( bash $h/walktest.sh $w/walktest $w/n$i takes > n$i.txt 2>&1 ) & [ $((i % 4)) = 0 ] && wait; done; wait
for i in 1 2 3 4 5 6 7 8; do echo "$i: $(grep -E '^WALK (ok|RED) |^        is' n$i.txt | cut -c1-110 | tr '\n' ';')"; done
echo ALLDONE
for k in 1 2; do grep -vE 'Fontconfig|^$' n$k/takes-fresh.out | sed -E "s#$w/[a-zA-Z0-9_-]*##g; s#http://localhost:[0-9]*#web#g; s#(&|%26)(port|to|from|document|frame|ids|child|blob)=[^ ]*##g" | cut -c1-200 | tail -n 9; echo ---; done
