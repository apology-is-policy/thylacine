set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 51995920299 -R apology-is-policy/thylacine -n native-program -D prog; zstd -q -d prog/*.zst -o pagepaint; chmod +x pagepaint
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
mkdir g; cp $h/taken.html $h/takentest.sh g/; bash g/takentest.sh $w/pagepaint $w/taken | cut -c1-200
grep -vE 'Fontconfig' taken/pings.out taken/pinged.out taken/leaving.out | cut -c1-200; grep ping taken/server.log | cut -c1-150
