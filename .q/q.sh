#!/bin/bash
# the report's three pages under the program from before the cures and under today's
export GH_TOKEN
sudo apt-get update -q > /dev/null 2>&1; sudo apt-get install -y -q libgles2 libegl1 libharfbuzz-icu0 > /dev/null 2>&1
echo "127.0.0.1 shop.test shop.te other.test" | sudo tee -a /etc/hosts > /dev/null
python3 repro.py > server.log 2>&1 & sleep 2
one() {
    mkdir -p "$1" && gh run download "$2" -R apology-is-policy/thylacine -n native-program -D "$1/prog" || { echo "no program $2"; return; }
    f=$(find "$1/prog" -name 'pagepaint.zst' | head -n 1); zstd -q -d "$f" -o "$1/pagepaint" && chmod +x "$1/pagepaint"
    for n in 1 2 3; do r=0; timeout 60 "$1/pagepaint" "http://shop.test:8000/$n" "$1/$n.png" 800 600 20 > "$1/$n.out" 2>&1 || r=$?; echo "$1 page $n rc $r: $(grep -oE 'its title is ".*|did not load.*|not done after.*' "$1/$n.out" | head -n 1)"; done
}
one before 51926875863
one after 51950843529
tail -n 40 server.log | cut -c1-180
echo REPRO END
