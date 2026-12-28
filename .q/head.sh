#!/bin/bash
# walktest.sh WALKTEST DIR [RUN...]: what stands in the address line, and whose files the page's process may have read, while a user goes back and forth between
# local pages and websites; then the same with websites that somebody else has taken over (taken.html says how). WALKTEST is walktest.cpp beside the engine.
# DIR (new) holds everything. A run is a list of steps, each with the line that it has to end with; one line "WALK ok|RED run, kind"; WALK END with the number of reds.
# A run that goes back comes in two kinds: kept, where WebKit may show a page again as it stood when the user left it, and fresh, where it has to load it.
set -uo pipefail
b=$1; here=$(cd "$(dirname "$0")" && pwd); mkdir "$2" || exit 1; d=$(cd "$2" && pwd); shift 2; only=" $* "; red=0; server=
trap '[ -z "$server" ] || kill "$server" 2> /dev/null; echo "WALK END $red red"' EXIT
export HOME=$d/home WEBKIT_TELLS=1; one=$d/one two=$d/two; mkdir -p "$one/sub" "$two" "$HOME/lib/webkit"; cd "$d" || exit 1
cat > one/a.html <<'PAGE'
<!DOCTYPE html><title>...</title><body><form><input name="words"></form><script>
// The page's name, what the history keeps for it, and what stands in its form. "same": it was there all the time.
const say = more => { document.title = `${location.pathname.split('/').pop().replace('.html', '')}${location.search} ${history.state ?? '-'} ${document.forms[0].words.value || '-'}${more ?? ''}`; };
addEventListener('pageshow', () => setTimeout(say)); addEventListener('popstate', () => setTimeout(say, 0, ' same'));
</script>
PAGE
for p in one/b.html one/sub/c.html two/b.html plain.html home/a.html; do cp one/a.html "$p"; done; ! grep -n 'of the web' "$here/taken.html" || { red=1; echo "WALK RED taken.html: it says what a local page's process may not be told"; exit 1; }; cp "$here/taken.html" .; cp taken.html one/; cp taken.html home/
for p in one/files-beside.js home/beside.js home/lib/other.js home/lib/webkit/own.js; do echo 'window.wasRead = true;' > "$p"; done; printf chosen > one/chosen.txt
python3 "$here/takenserve.py" "$d" > port.txt 2> server.log & server=$!
for _ in $(seq 100); do [ -s port.txt ] && break; sleep .1; done; port=$(cat port.txt); [ -n "$port" ] || { red=1; echo "WALK RED server: it did not start"; exit 1; }
web=http://localhost:$port L=file://$one/taken.html its="port=$port&to=$one/taken.html&from=$one/files-beside.js"

