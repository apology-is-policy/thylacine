set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w; cd $w
gh run download 52055906621 -R apology-is-policy/thylacine -n native-program -D prog
for f in $(find prog -name '*.zst'); do zstd -q -d $f -o $(basename ${f%.zst}); done; chmod +x *; ls | tr '\n' ' '
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
ONLY="pl-1 pb-1" bash $h/windowtest.sh $w/boosty $w/boosty $w/o > o.txt 2>&1
tail -n 4 o.txt | cut -c1-200
for r in pl-1 pb-1; do echo "=== $r"; python3 - $w/o/$r.out <<'PY'
import sys,re
last=None; n=0; loss=load=''
for l in open(sys.argv[1],errors='replace'):
    m=re.search(r'losses! x, it is "(\d+)"',l)
    if m: loss=m[1]; continue
    m=re.search(r'loading! 2, it is "(\d)"',l)
    if m: load=m[1]; continue
    m=re.match(r'PAGE (\S+) (\S+)',l)
    if m:
        now=(loss,load,m[1])
        if now!=last: print(m[2],'losses',loss,'loading',load,'page',m[1])
        last=now; continue
    print(l.rstrip()[:200])
PY
done
echo "=== server"; grep -vE 'never|HTTP/1' $w/o/server.err | cut -c1-120 | head -n 60; echo "never: $(grep -c never $w/o/server.err)"
for f in $w/o/at*.png; do echo "PIC $(basename $f)"; base64 -w0 $f | cut -c1-90000; echo; done > pics.txt; wc -c pics.txt
ONLY="pl-2 pb-2 pl-3 pb-3 roams-late roams-back" bash $h/windowtest.sh $w/boosty $w/boosty $w/o2 > o2.txt 2>&1; grep -E '^WINDOW .*roams' o2.txt
for r in pl-2 pb-2 pl-3 pb-3; do echo "$r $(grep -oE 'losses! x, it is "[0-9]+"' $w/o2/$r.out | tail -n 1) $(grep -oE 'loading! 2, it is "[0-9]+"' $w/o2/$r.out | tail -n 1)"; done
