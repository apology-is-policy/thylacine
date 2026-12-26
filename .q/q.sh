#!/bin/bash
# which paths without a leading slash does the engine hand to the kernel? With and without a home, a kept session and a private one.
gh run download 51926875863 -R apology-is-policy/thylacine -n native-program -D prog || echo "no program"
f=$(find prog -name 'pagepaint.zst' | head -n 1); zstd -q -d "$f" -o pagepaint && chmod +x pagepaint
sudo apt-get update -q > /dev/null 2>&1; sudo apt-get install -y -q strace libgles2 libegl1 libharfbuzz-icu0 > /dev/null 2>&1; ldd ./pagepaint | grep "not found" && exit 1
b=$PWD/pagepaint; mkdir www cwd home; cp stores.html sw.js www/; python3 -m http.server 8740 --bind 127.0.0.1 -d www > server.log 2>&1 & srv=$!; sleep 1; cd cwd || exit 1
one() { local n=$1 t0; shift; t0=$(date +%s); timeout 100 strace -f -qq -s 200 -e trace=%file,bind -o "../$n.trace" "$@" > "../$n.out" 2>&1; echo "== $n rc $? $(( $(date +%s) - t0 ))s: $(grep -oE 'its title is ".*|did not load.*|not done after.*' "../$n.out" | head -n 1 | cut -c1-500)"
  sleep 6; echo "calls $(wc -l < "../$n.trace"), WebKit's own directories in /tmp: $(grep -c 'mkdirat(.*"/tmp/WebKit-' "../$n.trace"); left: $(ls -dA /tmp/WebKit* /tmp/Blob* 2>/dev/null | tr '\n' ' '); here: $(ls -A | tr '\n' ' ')"
  grep -E 'AT_FDCWD, "([^/]|")|sun_path="[^/@]' "../$n.trace" | grep -v resumed | sed -E 's/^[0-9]+ +//' | sort | uniq -c | sort -rn | head -n 25 | cut -c1-200; }
u=http://127.0.0.1:8740/stores.html
one kept env HOME="$PWD/../home" "$b" --keep $u ../a.png 320 240 60
one private env HOME="$PWD/../home" "$b" $u ../b.png 320 240 60
one homeless env -u HOME "$b" --keep $u ../c.png 320 240 60
one oddhome env HOME=not/a/home "$b" --keep $u ../d.png 320 240 60
find ../home -type f | head -n 30 | cut -c1-200
grep -E '"[^"]*WebKit-[A-Za-z0-9]{6}' ../homeless.trace | sed -E 's/^[0-9]+ +//' | head -n 20 | cut -c1-200
kill $srv
