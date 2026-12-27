set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52046966903 -R apology-is-policy/thylacine -n native-program -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
ONLY="$(for i in $(seq 1 30); do for w in title trouble because line; do printf "br-$w-$i "; done; done)" bash $h/windowtest.sh $w/boosty $w/boosty $w/o > o.txt 2>&1; grep -vE 'Fontconfig' o.txt | cut -c1-260 | head -n 90
