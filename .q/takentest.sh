#!/bin/bash
# takentest.sh PROGRAM DIR [DEED...]: what the engine's own processes get when somebody else has taken them over, on a Linux host. taken.html speaks
# as such a page's process; the network's process is spoken for by links that it could have made in its two directories. PROGRAM is a pagepaint
# built with WebKit's testing interface for messages, and is asked for it by --taken. DIR (new) holds everything. One line "TAKEN ok|RED deed: what"
# per deed (`near` is the control: the forged question is one the reader answers); TAKEN END with the number of reds on every way out.
set -uo pipefail
b=$1; here=$(cd "$(dirname "$0")" && pwd); mkdir "$2" || exit 1; d=$(cd "$2" && pwd); shift 2; only=" $* "; red=0; server=
trap '[ -z "$server" ] || kill "$server" 2> /dev/null; echo "TAKEN END $red red"' EXIT
say() { if [ "$1" = 0 ]; then echo "TAKEN ok $2"; else echo "TAKEN RED $2"; red=$((red+1)); fi; }
wanted() { case $1 in pinged) set -- pings;; turns) set -- goes;; esac; [ "$only" = "  " ] || [[ $only == *" $1 "* ]]; }
title() { grep -oE 'its title is ".*' "$1" | tail -n 1 | sed -E 's/^its title is "//; s/"$//'; }
mkdir -p "$d/files" "$d/outside" "$d/home/victim"; cd "$d" || exit 1; cp "$here/taken.html" files/
# All of one length, since a name is written over another.
for p in files/files-beside.js files/files-nearby.js outside/secret-one.js; do echo 'window.wasRead = true;' > "$p"; done
echo '<!DOCTYPE html><title>...</title><script>setTimeout(() => { document.title = "another page"; }, 500)</script>window.wasRead' | tee files/another1.html > outside/another1.html
python3 - "$d/files" > port.txt 2> server.log <<'PY' & server=$!
import http.server, os, socketserver, sys
visits = 0
class Answer(http.server.BaseHTTPRequestHandler):
    def do_POST(self): self.send_response(204); self.end_headers()
    def do_GET(self):
        global visits
        page = self.path.startswith('/taken.html')
        if self.path.startswith('/moved-'): self.send_response(302); self.send_header('Location', '/none' + 'p' * int(self.path[7:])); self.send_header('Cache-Control', 'no-store'); self.end_headers(); return
        body = open(os.path.join(sys.argv[1], 'taken.html'), 'rb').read() if page else b'x'
        if self.path == '/visit': visits += 1; body = b'%d' % visits
        self.send_response(204 if self.path.startswith('/none') else 200)
        self.send_header('Content-Type', 'text/html' if page else 'text/plain'); self.send_header('Cache-Control', 'no-store'); self.send_header('Access-Control-Allow-Origin', '*'); self.end_headers()
        if not self.path.startswith('/none'): self.wfile.write(body)
class Server(socketserver.ThreadingTCPServer): allow_reuse_address = daemon_threads = True
with Server(('127.0.0.1', 0), Answer) as server:
    print(server.server_address[1], flush=True); server.serve_forever()
PY
for _ in $(seq 100); do [ -s port.txt ] && break; sleep .1; done; port=$(cat port.txt); [ -n "$port" ] || { say 1 "server: it did not start"; exit 1; }

# deed, the right answer, where it is said, from, to. Three at a time.
runs=()
ask() {
    local n=$1; wanted "$n" || return 0; [ ${#runs[@]} -lt 3 ] || all
    # With the testing interface a message that is not right is passed over and nobody is ended for it; the deed that asks for an end goes without.
    local taken=--taken; [ "$n" != pings ] || taken=
    (timeout 40 "$b" $taken "$3#from=$4&to=$5&port=$port" "$n.png" 320 240 20 > "$n.out" 2>&1; t=$(title "$n.out")
     grep -q "the page's process ended" "$n.out" && t="$t its process was ended"; [[ $t =~ $2 ]]; echo "$? $n: $t" > "$n.says") & runs+=("$! $n")
}
all() { local r; for r in "${runs[@]}"; do wait "${r% *}"; read -r ok what < "${r#* }.says"; say "$ok" "$what"; done; runs=(); }
f=$d/files o=$d/outside page=file://$d/files/taken.html site=http://localhost:$port/taken.html certificates=/etc/ssl/certs/ca-certificates.crt
ended='.*its process was ended'
ask near '^file: read$' "$page?file" "$f/files-beside.js" "$f/files-nearby.js"
ask far '^file: refused$' "$page?file" "$f/files-beside.js" "$o/secret-one.js"
ask before '^asks: refused$' "$page?leaves" "$f/files-beside.js" "$f/files-beside.js"
# The page that the tab showed before stands in its history. That is no leave to read it.
cp files/taken.html files/taken-first.html; cp files/taken.html files/taken-other.html
ask history '^asks: refused$' "file://$f/taken-first.html?leaves" "$f/taken-other.html" "$f/taken-first.html"
ask blob "^(blob: refused|$ended)$" "$site?blob" "" "$certificates"
ask fileblob "^(fileblob: refused|$ended)$" "$site?fileblob" "" "$certificates"
ask load '^load: refused$' "$site?load" "" "$certificates"
# A website sends its tab to a local page: to any, and to the very one that the tab showed before.
ask goes '^goes: stayed$' "$site?goes" "" "$o/another1.html"
ask turns '^came: here$' "$site?turns" "" ""
ask returns '^goes: stayed$' "$page?returns" "" ""
ask pings '^another page$' "$page?pings" "$f/files-beside.js" "$f/another1.html"
ask pinged '^another page$' "$page?pinged" "$f/files-beside.js" "$f/another1.html"
all
if wanted pings; then grep -q 'POST /pinged ' server.log; say $? "pinged: and the question went out"; fi

# What the network's process can write is its store and its directory for a while. Links in them lead nowhere.
echo precious > home/victim/kept.txt; mkdir home/victim/cache; echo precious > home/victim/cache/kept.txt; whole=$(cd home && find victim -type f -exec cksum {} + | sort)
unhurt() { [ "$(cd home && find victim -type f -exec cksum {} + | sort)" = "$whole" ] && [ "$(find home/victim | wc -l)" = 4 ]; }
export HOME=$d/home; lib=$HOME/lib/webkit
printf '%s\n' '<!DOCTYPE html><title>...</title><script>setTimeout(() => { document.title = "gone on"; }, +location.hash.slice(1))</script>' > going.html
if wanted links; then
    "$b" --keep "file://$d/going.html#100" links.png 320 240 20 > links-1.out 2>&1; find "$lib" | sed "s#^$HOME/##" | sort > links-1.txt; [ -d "$lib/kept" ] && [ ! -e "$lib/tmp" ] && [ -d "$lib/own" ]; say $? "links: there is a library to lie in: $(ls "$lib" | tr '\n' ' ')"
    for place in data cache; do for name in $(ls "$lib/own/$place" "$lib/kept/$place" 2> /dev/null | grep -v : | sort -u) websql mediakeys salts; do
        rm -rf "${lib:?}/kept/$place/$name"; mkdir -p "$lib/kept/$place"; ln -s "$HOME/victim" "$lib/kept/$place/$name"; done; done
    mkdir -p "$lib/tmp/deep"; ln -s "$HOME/victim" "$lib/tmp/away"; ln -s "$HOME/victim/cache" "$lib/tmp/deep/away"; echo x > "$lib/tmp/deep/x"
    "$b" --keep "file://$d/going.html#100" links.png 320 240 20 > links-2.out 2>&1; [ "$(title links-2.out)" = "gone on" ] && unhurt; say $? "links: a browser with links in its store hurts nothing behind them"
    [ ! -e "$lib/tmp" ]; say $? "links: and the directory for a while is gone: $(ls -A "$lib/tmp" 2> /dev/null | tr '\n' ' ')"
    rm -rf "${lib:?}/kept/data"; ln -s "$HOME/victim" "$lib/kept/data"
    "$b" --keep "file://$d/going.html#100" links.png 320 240 20 > links-3.out 2>&1; unhurt; say $? "links: nor when all its data is a link: $(find home/victim | wc -l) names"
fi
if wanted private; then
    was=$(ls -d /tmp/WebKit-?????? 2> /dev/null); "$b" "file://$d/going.html#4000" private.png 320 240 20 > private.out 2>&1 & run=$!; new=
    for _ in $(seq 60); do new=$(ls -d /tmp/WebKit-?????? 2> /dev/null | grep -vxF "${was:-none}" | head -n 1); [ -n "$new" ] && [ -d "$new/files" ] && break; sleep .05; done
    ln -s "$HOME/victim" "$new/files/away"; mkdir "$new/files/deep"; ln -s "$HOME/victim/cache" "$new/files/deep/away"; made=$?; wait "$run"
    [ "$made" = 0 ] && unhurt && [ ! -e "$new" ]; say $? "private: a session that keeps nothing follows no link when it clears up (${new##*/})"
fi
exit 0
