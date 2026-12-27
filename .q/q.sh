set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52041873053 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name 'pagepaint.zst'); do zstd -q -d $f -o pagepaint; done; chmod +x pagepaint
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
s=$(date +%s); bash $h/littertest.sh $w/pagepaint $w/litter; echo "$(( $(date +%s) - s )) s"
for o in litter/*.out; do echo "--- $o"; tail -n 6 $o | cut -c1-220; done; ls /tmp | head
