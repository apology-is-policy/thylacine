set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52179570148 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
cat $h/head.sh > $h/one.sh
cat >> $h/one.sh <<'INNER'
other=${web/localhost/127.0.0.1}
timeout 60 $b $KIND --taken $(eval echo "$STEPS") > out.txt 2>&1; echo "== $NAME rc $?"; grep -E '^WALK|^NOTE|^TOLD|rror' out.txt | grep -v Fontconfig | cut -c1-260 | uniq -c | head -40; grep -vE '^WALK|^NOTE|^TOLD|Fontconfig' out.txt | cut -c1-200 | sort | uniq -c | sort -rn | head -8; tail -n 6 server.log
INNER
sed -i 's,here=$(cd "$(dirname "$0")" && pwd),here='"$h," $h/one.sh
walk() { export NAME=$1 KIND=$2 STEPS=$3; bash $h/one.sh $w/walktest $w/$1 2>&1 | grep -v 'WALK END'; }
r='open=$L?makes#then=relends\&$its'
unset WEBKIT_PLANTED; walk none "" "$r"' later=500 crash open=file://$two/none.html go=0 later=1500 js=document.title=location.href'
for n in 52 43 17; do export WEBKIT_PLANTED=$n; walk p$n "" "$r"' later=500 crash open=file://$two/none.html go=0 later=1500 js=document.title=location.href'; walk f$n --fresh "$r"' later=500 crash open=file://$two/none.html go=0 later=1500 js=document.title=location.href'; done
export WEBKIT_PLANTED=52; walk noopen "" "$r"' later=500 crash go=0 later=1500'
walk alive "" "$r"' later=500 open=file://$two/none.html go=0 later=1500'
echo ALLDONE
