set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52043623853 -R apology-is-policy/thylacine -n native-program -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
ONLY="endsx-trouble endsx-because endsx-loading ends silent ends-away ends-awaited hangs-left hangs-later hangs-waiting slow ends-two back-ends back-restless back-moves back-frame reload-click moved-away blank-waits opens-next released restless steals hangs" bash $h/windowtest.sh $w/boosty $w/boosty $w/o > o.txt 2>&1; grep -vE 'Fontconfig' o.txt | cut -c1-260 | head -n 90
