set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52067996920 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
unset WEBKIT_PLANTED
cat $h/head.sh > $h/one.sh
cat >> $h/one.sh <<'INNER'
other=${web/localhost/127.0.0.1}
timeout 60 $b --fresh $(eval echo "$STEPS") > out.txt 2>&1; echo "== $NAME rc $?"; grep -E '^WALK|^NOTE|^TOLD' out.txt | cut -c1-230
INNER
sed -i 's,here=$(cd "$(dirname "$0")" && pwd),here='"$h," $h/one.sh
walk() { NAME=$1 STEPS=$2 bash $h/one.sh $w/walktest $w/$1 2>&1 | grep -v 'WALK END'; }
r='open=$web/v.html js=location.replace\(\"$web/once.html\"\)'
walk sites "$r"' open=$other/w.html back forward back forward'
walk script "$r"' open=$other/w.html back js=history.forward\(\) back'
walk goes "$r"' open=$other/w.html back go=1 back'
walk onward "$r"' open=$other/w.html back open=$web/v.html back forward'
walk same "$r"' open=$web/w.html back forward back'
echo ALLDONE
