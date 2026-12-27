set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52046948547 -R apology-is-policy/thylacine -n native-planted -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
unset WEBKIT_PLANTED
sed -i 's/^run library <<STEPS/run k1 <<STEPS\nopen=file:\/\/$one\/a.html => x\njs=location.replace("$web\/none") => x\nopen=$web\/w.html => x\nback => x\nSTEPS\nrun k2 <<STEPS\nopen=file:\/\/$one\/a.html => x\njs=history.replaceState("kept", "", "?kept"); say() => x\nopen=$web\/w.html => x\nback => x\nSTEPS\nrun k3 <<STEPS\nopen=file:\/\/$one\/a.html => x\njs=location.href="$web\/none" => x\njs=history.replaceState("kept", "", "?kept"); say() => x\nopen=$web\/w.html => x\nback => x\nSTEPS\nrun k4 <<STEPS\nopen=file:\/\/$one\/a.html => x\njs=location.replace("$web\/none") => x\njs=history.replaceState("kept", "", "?kept"); say() => x\nopen=file:\/\/$two\/b.html => x\nback => x\nSTEPS\nrun k5 <<STEPS\nopen=file:\/\/$one\/a.html => x\njs=location.replace("$web\/none") => x\njs=history.replaceState("kept", "", "?kept"); say() => x\nreload => x\nSTEPS\nrun library <<STEPS/' $h/walktest.sh
bash $h/walktest.sh $w/walktest $w/k k1 k2 k3 k4 k5 keeps > k.txt 2>&1; cut -c1-170 k.txt | grep -v wanted | head -n 60
bash $h/walktest.sh $w/walktest $w/all > a.txt 2>&1; tail -n 1 a.txt; grep -c 'WALK RED' a.txt; grep -E 'WALK RED|a website was told|^        is|^ +open|^ +back' a.txt | cut -c1-170 | head -n 40; grep -hE 'TOLD' all/*.out | sort | uniq -c | sort -rn | cut -c1-150 | head -n 12
