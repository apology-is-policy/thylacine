set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52062113745 -R apology-is-policy/thylacine -n native-program -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
ONLY="lists lists-long menu saves-names saves-near gives gives-not gives-many gives-dir clip-field clip-rich clip-line clip-much-2 clip-much-5" timeout 600 bash $h/windowtest.sh $w/boosty $w/boosty $w/o > o.txt 2>&1
grep -v Fontconfig o.txt | cut -c1-1000 | tail -n 70
cd $w/o; for f in much-2-*.png much-5-*.png dir.png gives.png menu.png lists*.png; do [ -f $f ] || continue; echo "PICTURE $f"; base64 -w 200 $f; echo PICEND; done
exit 0
