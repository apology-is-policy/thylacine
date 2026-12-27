set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52052825558 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
unset WEBKIT_PLANTED
sed -i 's/^run library <<STEPS/run k1 <<STEPS\nopen=file:\/\/$one\/a.html => x\njs=location.replace("$web\/none") => x\nopen=$web\/w.html => x\nback => x\nSTEPS\nrun k2 <<STEPS\nopen=file:\/\/$one\/a.html => x\njs=history.replaceState("kept", "", "?kept"); say() => x\nopen=$web\/w.html => x\nback => x\nSTEPS\nrun k3 <<STEPS\nopen=file:\/\/$one\/a.html => x\njs=location.href="$web\/none" => x\njs=history.replaceState("kept", "", "?kept"); say() => x\nopen=$web\/w.html => x\nback => x\nSTEPS\nrun k4 <<STEPS\nopen=file:\/\/$one\/a.html => x\njs=location.replace("$web\/none") => x\njs=history.replaceState("kept", "", "?kept"); say() => x\nopen=file:\/\/$two\/b.html => x\nback => x\nSTEPS\nrun k5 <<STEPS\nopen=file:\/\/$one\/a.html => x\njs=location.replace("$web\/none") => x\njs=history.replaceState("kept", "", "?kept"); say() => x\nreload => x\nSTEPS\nrun library <<STEPS/' $h/walktest.sh
show() { grep -vE 'Fontconfig|^$' "$1" | sed "s#$w/[a-zA-Z0-9_-]*##g; s#http://localhost:[0-9]*#web#g" | cut -c1-${3:-210} | head -n ${2:-26}; }
bash $h/walktest.sh $w/walktest $w/k k1 k3 keeps > k.txt 2>&1
for r in k1 k3 keeps; do echo "=== $r kept"; show k/$r-kept.out 30; done
for x in 26:late 28:childs 41:tells 43:names 46:races 52:lends-late 54:weighs; do n=${x%:*} r=${x#*:}
    ( WEBKIT_PLANTED=$n bash $h/walktest.sh $w/walktest $w/p$n $r > p$n.txt 2>&1 ) & done; wait
for x in 26:late 28:childs 41:tells 43:names 46:races 52:lends-late 54:weighs; do n=${x%:*} r=${x#*:}; for k in kept fresh; do echo "=== $n $r $k: $(grep -E "^WALK (ok|RED) $r, $k" p$n.txt)"; show p$n/$r-$k.out 14; done; done
echo ALLDONE
