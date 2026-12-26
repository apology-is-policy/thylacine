#!/bin/bash
# round 15's program (without the cure) under the new keeptest
export GH_TOKEN
gh run download 51924369121 -R apology-is-policy/thylacine -n native-program -D prog || echo "no program"
f=$(find prog -name 'pagepaint.zst' | head -n 1); zstd -q -d "$f" -o pagepaint && chmod +x pagepaint
sudo apt-get update -q > /dev/null 2>&1; sudo apt-get install -y -q libgles2 libegl1 libharfbuzz-icu0 > /dev/null 2>&1; ldd ./pagepaint | grep "not found" && exit 1
TRUST=0 timeout 400 bash keeptest.sh "$PWD/pagepaint" keep 2>&1 | grep -E 'RED|END|frames|passing|homeless|frames|/tmp'
tail -n 3 keep/frames-homeless.out | cut -c1-300; ls -la keep/cwd /tmp | grep -iE 'blob|webkit' | head
