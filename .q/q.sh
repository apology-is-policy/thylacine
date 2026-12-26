#!/bin/bash
# what the programs from before the cookie cures answer: the older one before review round 2's, the newer one before round 3's
export GH_TOKEN
sudo apt-get update -q > /dev/null 2>&1; sudo apt-get install -y -q libgles2 libegl1 libharfbuzz-icu0 > /dev/null 2>&1
one() {
    mkdir -p "$1" && gh run download "$2" -R apology-is-policy/thylacine -n native-program -D "$1/prog" || { echo "no program $2"; return; }
    f=$(find "$1/prog" -name 'pagepaint.zst' | head -n 1); zstd -q -d "$f" -o "$1/pagepaint" && chmod +x "$1/pagepaint"
    TRUST=1 timeout 700 bash keeptest.sh "$PWD/$1/pagepaint" "$1/keep" > "$1/said" 2>&1
    grep -E '^KEEP (RED|ok) (prefix|lines|sites)' "$1/said" | cut -c1-700 | sed "s/^/$1 /" | fold -w 230
    echo "$1: $(grep -c '^KEEP ok' "$1/said") ok, $(grep -c '^KEEP RED' "$1/said") red"
}
one before2 51926875863
one before3 51941621888
echo BEFORE END
