#!/bin/bash
# the program of the native run in ./run, under keeptest again and again for 12 minutes: which legs are ever red
export GH_TOKEN
id=$(cat run); gh run download "$id" -R apology-is-policy/thylacine -n native-program -D prog || { echo "no program"; exit 1; }
f=$(find prog -name 'pagepaint.zst' | head -n 1); zstd -q -d "$f" -o pagepaint && chmod +x pagepaint
sudo apt-get update -q > /dev/null 2>&1; sudo apt-get install -y -q libgles2 libegl1 libharfbuzz-icu0 > /dev/null 2>&1; ldd ./pagepaint | grep "not found" && exit 1
t=$SECONDS; n=0
while [ $((SECONDS - t)) -lt 330 ]; do n=$((n+1)); TRUST=1 timeout 300 bash keeptest.sh "$PWD/pagepaint" "keep$n" > "out$n" 2>&1; echo "round $n: $(grep -c '^KEEP ok' "out$n") ok; $(grep -E '^KEEP RED' "out$n" | sed -E 's/^KEEP RED ([^:]*).*/\1/' | sort -u | cut -c1-40 | tr '\n' ';')"; done
echo "ROUNDS $n"
