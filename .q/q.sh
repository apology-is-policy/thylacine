set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52051462568 -R apology-is-policy/thylacine -n native-program -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
ONLY="$(for i in $(seq 1 120); do printf "br-$i "; done; for i in $(seq 1 6); do for ms in 900 2500; do printf "bl-$ms-$i rl-$ms-$i "; done; done)" bash $h/windowtest.sh $w/boosty $w/boosty $w/o > o.txt 2>&1
echo "br ok $(grep -cE '^WINDOW ok br-' o.txt) red $(grep -cE '^WINDOW RED br-' o.txt)"; grep -E '^WINDOW .*(bl|rl)-' o.txt | cut -c1-120
for f in $w/o/bl-*.out $w/o/rl-*.out; do echo "$(basename $f) $(grep -E 'wrong|waited' $f | head -n 1 | cut -c1-140)"; done
grep -E '^WINDOW RED br-' o.txt | head -n 5; for f in $(grep -oE '^WINDOW RED br-[0-9]+' o.txt | head -n 5 | cut -d' ' -f3); do tail -n 4 $w/o/$f.out | cut -c1-200; done
tail -n 1 o.txt
