#!/bin/bash
# round 17's program (before the cures of review round 2) under the new keeptest: which of the new legs are red on it
export GH_TOKEN
gh run download 51926875863 -R apology-is-policy/thylacine -n native-program -D prog || echo "no program"
f=$(find prog -name 'pagepaint.zst' | head -n 1); zstd -q -d "$f" -o pagepaint && chmod +x pagepaint
sudo apt-get update -q > /dev/null 2>&1; sudo apt-get install -y -q libgles2 libegl1 libharfbuzz-icu0 > /dev/null 2>&1; ldd ./pagepaint | grep "not found" && exit 1
TRUST=1 timeout 900 bash keeptest.sh "$PWD/pagepaint" keep 2>&1 | grep -E '^KEEP|rror' | cut -c1-330
for f in keep/crowd.out keep/logs.out keep/lines.out keep/shut.out keep/prefix-kept.out; do echo "== $f"; tail -n 3 "$f" | cut -c1-300; done
grep -c . keep/server.log; grep -E 'Traceback|Error' keep/server.log | sort | uniq -c | head
