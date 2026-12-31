#!/bin/bash
# walktest.sh WALKTEST DIR [RUN...]: what stands in the address line, and whose files the page's process may have read, while a user goes back and forth between
# local pages and websites; then the same with websites that somebody else has taken over (taken.html says how). WALKTEST is walktest.cpp beside the engine.
# DIR (new) holds everything. A run is a list of steps, each with the line that it has to end with; one line "WALK ok|RED run, kind"; WALK END with the number of reds.
# A run that goes back comes in two kinds: kept, where WebKit may show a page again as it stood when the user left it, and fresh, where it has to load it.
set -uo pipefail
b=$1; here=$(cd "$(dirname "$0")" && pwd); mkdir "$2" || exit 1; d=$(cd "$2" && pwd); shift 2; only=" $* "; red=0; server=
trap '[ -z "$server" ] || kill $server 2> /dev/null; for m in "$d"/stored-*; do ! mountpoint -q "$m" || sudo -n umount -l "$m"; done; echo "WALK END $red red"' EXIT
export HOME=$d/home; one=$d/one two=$d/two; mkdir -p "$one/sub" "$two" "$HOME/lib/webkit"; cd "$d" || exit 1
cat > one/a.html <<'PAGE'
<!DOCTYPE html><title>...</title><body><form><input name="words"></form><script>
// The page's name, what the history keeps for it, and what stands in its form. "same": it was there all the time.
const say = more => { document.title = `${location.pathname.split('/').pop().replace('.html', '')}${location.search} ${history.state ?? '-'} ${document.forms[0].words.value || '-'}${more ?? ''}`; };
addEventListener('pageshow', () => setTimeout(say)); addEventListener('popstate', () => setTimeout(say, 0, ' same'));
</script>
PAGE
for p in one/b.html one/sub/c.html two/b.html plain.html home/a.html; do cp one/a.html "$p"; done; ! grep -n 'of the web' "$here/taken.html" || { red=1; echo "WALK RED taken.html: it says what a local page's process may not be told"; exit 1; }; cp "$here/taken.html" .; cp taken.html one/; cp taken.html home/; for p in . one two; do cp "$here/stores.html" $p/; done
for p in one/files-beside.js home/beside.js home/lib/other.js home/lib/webkit/own.js; do echo 'window.wasRead = true;' > "$p"; done; printf chosen > one/chosen.txt
python3 "$here/takenserve.py" "$d" > port.txt 2> server.log & server=$!
# The same websites once more, on another port.
python3 "$here/takenserve.py" "$d" > port2.txt 2> server2.log & server+=" $!"
for _ in $(seq 100); do [ -s port.txt ] && [ -s port2.txt ] && break; sleep .1; done; port=$(cat port.txt) port2=$(cat port2.txt); [ -n "$port" ] && [ -n "$port2" ] || { red=1; echo "WALK RED server: it did not start"; exit 1; }
web=http://localhost:$port L=file://$one/taken.html its="port=$port&to=$one/taken.html&from=$one/files-beside.js"

# After a change of the window a title of before may come late.
said='( \(said .*\))?'
runs=()
# run NAME [--taken] < "step => title | address | place | which of how many" for each step; a line that begins with ~ is a pattern, and with " || " in it
# the first half is for the kind kept and the second for fresh.
run() {
    local n=$1 taken=${2-} kind kinds=kept; [ "$only" = "  " ] || [[ $only == *" $n "* ]] || { cat > /dev/null; return 0; }
    cat > "$n.run"; if grep -qE '^(back|forward|go=)' "$n.run" || [ "$n" = hurries ]; then kinds="kept fresh"; fi
    # Their server gives a page once.
    case $n in stays | stays-here | overtaken | adds-on | reloads-on | ends-on | crosses | drops* | replaces-* | writes-on | poses) kinds=fresh;; leaves-on) kinds=kept;; goes-out | stores | reopens-cache) kinds="kept stored";; fills-frame | remembers | counted-local | stores-vary | clears-together | saves-before-leaving | fills-disk-index | repairs-cache | repairs-header | reads-during-save | saves-inline | reads-beside | reads-beside-frames | reads-after-crash | clears-in-turn | clears-removed | saves-varying | keeps-request | keeps-damaged | keeps-shut | counts-failed | breaks-off | keeps-list | forgets-removed | begins-late | measures-beside | clears-while-reading | fails-write | forgets-body | answers-while-busy | removes-* | names-* | clears-while-writing) kinds=stored;; saves-together | saves-request | many-caches | saves-forty | reuses-cache-name | deletes-while-opening) kinds="kept stored";; idle-shared | leaves-shared | restarts-shared | idle-install) kinds=fresh;; esac
    for kind in ${WALK_KINDS:-$kinds}; do [ ${#runs[@]} -lt 4 ] || all; one "$n" "$kind" $taken & runs+=("$! $n-$kind"); done
}
# First start in this walk's new home, which keeps one body. Then the body gets shorter (repairs-cache), its record goes (forgets-body), or the list of the caches loses
# its end (keeps-damaged) or its leave to be read (keeps-shut).
prepare() {
    local walk=$1; shift; [ "$HOME" = "$d/stored-$walk" ] || return 1
    timeout 90 "$b" "$@" "open=$web/w.html" "js=document.title='...'; (async () => { const c=await caches.open('repair'); await c.put('/body',new Response('Q'.repeat(100000))); document.title=await (await c.match('/body')).text() === 'Q'.repeat(100000) ? 'original' : 'wrong'; })()" || return 1
    grep -q '^WALK 2: original | ' "$o.before" && ! grep -q '^TOLD ' "$o.before" || return 1
    python3 - "$HOME/lib/webkit" "$walk" <<'BODY'
from pathlib import Path
import os, stat, sys
root, walk = Path(sys.argv[1]), sys.argv[2]
body, = root.rglob('Records/*/*/*-blob')
if body.resolve() != body.absolute() or not stat.S_ISREG(body.lstat().st_mode):
    sys.exit('unexpected path for test body')
with body.open('r+b') as f:
    if os.fstat(f.fileno()).st_nlink != 1 or f.read(100001) != b'Q' * 100000:
        sys.exit('unexpected test body')
    if walk == 'repairs-cache': f.truncate(50000)
if walk == 'forgets-body': body.with_name(body.name.removesuffix('-blob')).unlink()
if walk == 'keeps-damaged':
    names, = root.rglob('cacheslist'); os.truncate(names, names.stat().st_size - 10)
if walk == 'keeps-shut':
    names, = root.rglob('cacheslist'); names.chmod(0)
    if os.access(names, os.R_OK): sys.exit('this user reads what nobody may read')
BODY
}
# A walk whose disk gets full has one of its own, 48 MB of memory. Without it there is nothing to ask.
small() {
    [ "$HOME" = "$d/stored-$1" ] && sudo -n mount -t tmpfs -o "size=48m,mode=700,uid=$(id -u),gid=$(id -g)" walktest "$HOME" && mkdir -p "$HOME/lib/webkit"
}
# While the walk runs, and in turns with its page: when the one body of its new home is saved, its record goes (repairs-header), or nothing can be written beside it until
# the page has tried (fails-write). Says "done" at the end.
meddle() {
    [ "$HOME" = "$d/stored-$1" ] || return 1
    python3 - "$1" "$HOME/lib/webkit" "http://127.0.0.1:$port" <<'MEDDLE'
from pathlib import Path
import stat, sys, urllib.request
walk, root, web = sys.argv[1], Path(sys.argv[2]), sys.argv[3]
def ask(what): return urllib.request.urlopen(f'{web}/{what}', timeout=60).read()
def hear(word):
    if not any(ask(f'wait-signal?{walk}-{word}') == b'heard' for _ in range(6)): sys.exit(f'nobody said {word}')
hear('saved')
if walk == 'removes-on-error':
    names, = root.rglob('cacheslist'); place = names.parent
    if names.resolve() != names.absolute() or not stat.S_ISREG(names.lstat().st_mode): sys.exit('unexpected path for the list')
    mode = stat.S_IMODE(place.stat().st_mode); place.chmod(0o500)
    try: ask(f'signal?{walk}-shut'); hear('tried')
    finally: place.chmod(mode)
    ask(f'signal?{walk}-ready'); print('done'); sys.exit()
body, = root.rglob('Records/*/*/*-blob')
record = body.with_name(body.name.removesuffix('-blob'))
for file in (body, record):
    if file.resolve() != file.absolute() or not stat.S_ISREG(file.lstat().st_mode): sys.exit('unexpected path for a test file')
if walk == 'repairs-header': record.unlink()
else:
    mode = stat.S_IMODE(body.parent.stat().st_mode); body.parent.chmod(0o500)
    try: ask(f'signal?{walk}-shut'); hear('tried')
    finally: body.parent.chmod(mode)
ask(f'signal?{walk}-ready'); print('done')
MEDDLE
}
one() {
    local n=$1 kind=$2 o=$1-$2 line words=(); shift 2; [ "$kind" = kept ] || set -- "$@" "--$kind"
    # The kind stored: with a browser that keeps what websites leave, in a home of its own. An address that a taken website was given for its deed may stand anywhere.
    export WEBKIT_TELLS=$d; [[ " $* " != *" --taken "* ]] || WEBKIT_TELLS=taken; [ "$kind" != stored ] || { export HOME=$d/stored-$n; mkdir -p "$HOME/lib/webkit"; }
    case $n in repairs-cache | forgets-body | keeps-damaged | keeps-shut) prepare "$n" "$@" > "$o.before" 2>&1 || { echo "WALK RED $n, $kind (setup, see $o.before)" > "$o.says"; return; };; esac
    case $n in removes-when-full | removes-together | removes-while-held) small "$n" > "$o.before" 2>&1 || { echo "WALK RED $n, $kind (no small disk: $(tail -n 1 "$o.before"))" > "$o.says"; return; };; esac
    # No page is kept: it goes when it is left.
    [ "$n" != saves-before-leaving ] || set -- "$@" --fresh
    while IFS= read -r line; do words+=("${line% => *}"); done < "$n.run"
    case $n in repairs-header | fails-write | counts-failed | removes-on-error) meddle "$n" > "$o.meddled" 2>&1 & esac
    timeout 170 "$b" "$@" "${words[@]}" > "$o.out" 2>&1
    case $n in repairs-header | fails-write | counts-failed | removes-on-error) wait; grep -qx done "$o.meddled" || { echo "WALK RED $n, $kind (its files were not touched: $(tail -n 1 "$o.meddled"))" > "$o.says"; return; };; esac
    python3 - "$n" "$kind" "$d" "$port" <<'PY' > "$o.says"
import glob, re, sys
n, kind, d, port = sys.argv[1:]; bad = 0
def plain(x): return re.sub(r'#\S*', '#', re.sub(r'(blob:)\S*', r'\1', x.replace('file://' + d, '').replace(d, '').replace('http://localhost:' + port, 'web')))
got = {int(m[1]): plain(m[2]) for m in re.finditer(r'^WALK (\d+): (.*)$', open(f'{n}-{kind}.out', errors='replace').read(), re.M)}
for i, line in enumerate(open(n + '.run').read().splitlines(), 1):
    step, wanted = line.rsplit(' => ', 1); is_silent = step.split('=')[0].endswith('!'); is_there = got.get(i, 'nothing')
    if ' || ' in wanted: wanted = wanted.split(' || ')[kind == 'fresh']
    if not is_silent and not (re.fullmatch(wanted[1:], is_there) if wanted[0] == '~' else wanted == is_there): bad += 1; print(f'      {plain(step)[:150]}\n        wanted {wanted}\n        is     {is_there}')
if re.search(r'^timeout: the monitored command dumped core$', open(f'{n}-{kind}.out', errors='replace').read(), re.M): bad += 1; print('      the browser dumped core')
# What the browser itself has sent, as an engine says it that plant.py has been over: to a website's process never what stood in a local page, nor where one is, and
# to a local page's never what a website wrote.
for said in sorted(set(re.findall(r'^TOLD (.*)$', open(f'{n}-{kind}.out', errors='replace').read(), re.M))): bad += 1; print(f'      a process was told {said}')
# What a local page keeps never lies on the disk, and what a website keeps does.
if n in ('saves-inline', 'forgets-body', 'clears-removed'):
    blobs = glob.glob(f'{d}/stored-{n}/lib/webkit/**/Records/*/*/*-blob', recursive=True)
    if blobs: bad += 1; print(f'      {len(blobs)} separate bodies remain after the walk')
if n in ('keeps-damaged', 'keeps-shut'):
    blobs = glob.glob(f'{d}/stored-{n}/lib/webkit/**/Records/*/*/*-blob', recursive=True)
    if len(blobs) != 1: bad += 1; print(f'      {len(blobs)} separate bodies remain after the walk')
if n in ('counts-failed', 'saves-inline'):
    sizes = [int(open(p).read()) for p in glob.glob(f'{d}/stored-{n}/lib/webkit/**/estimatedsize', recursive=True)]; least, most = (100000, 150000) if n == 'counts-failed' else (4, 50000)
    if len(sizes) != 1 or not least <= sizes[0] < most: bad += 1; print(f'      the size on the disk says {sizes}')
if n in ('breaks-off', 'forgets-removed'):
    root = f'{d}/stored-{n}/lib/webkit/**/'; wanted = 1 if n == 'breaks-off' else 2
    files = [p for p in glob.glob(root + 'Records/*/*/*', recursive=True)]; blobs = [p for p in files if p.endswith('-blob')]; places = glob.glob(root + 'Records/*/*/', recursive=True)
    if [len(blobs), len(files) - len(blobs), len(places)] != [wanted] * 3: bad += 1; print(f'      {len(blobs)} separate bodies remain after the walk, {len(files) - len(blobs)} records, {len(places)} caches; wanted {wanted} of each')
    sizes = [int(open(p).read()) for p in glob.glob(root + 'estimatedsize', recursive=True)]
    if len(sizes) != 1 or not wanted * 100000 <= sizes[0] < wanted * 150000: bad += 1; print(f'      the size on the disk says {sizes}')
# Of the new list nothing stays beside the old one, and of a removed cache nothing at all.
if n.startswith(('removes-', 'names-')) or n == 'clears-while-writing':
    beside = glob.glob(f'{d}/stored-{n}/lib/webkit/**/cacheslist.new', recursive=True)
    if beside: bad += 1; print(f'      {len(beside)} unfinished lists remain after the walk')
if n in ('removes-when-full', 'removes-together'):
    places = glob.glob(f'{d}/stored-{n}/lib/webkit/**/Records/*/*/', recursive=True); wanted = 1 if n == 'removes-when-full' else 0
    if len(places) != wanted: bad += 1; print(f'      {len(places)} caches remain on the disk after the walk, wanted {wanted}')
if (n, kind) == ('stores', 'stored'):
    kept = ['http' in open(p, errors='replace').read() for p in glob.glob(f'{d}/stored-{n}/lib/webkit/**/origin', recursive=True)]
    if not any(kept) or not all(kept): bad += 1; print(f'      on the disk lies what {kept.count(True)} websites and {kept.count(False)} others have kept')
print(f'WALK {"RED" if bad else "ok"} {n}, {kind}')
PY
}
all() { local r; for r in "${runs[@]}"; do wait "${r% *}"; if grep -q '^WALK ok' "${r#* }.says"; then cat "${r#* }.says"; else red=$((red + 1)); tail -n 1 "${r#* }.says"; sed '$d' "${r#* }.says"; fi; done; runs=(); }

run plain <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=document.forms[0].words.value='typed' => a - - | /one/a.html | /one/ | 1/1
open=$web/w.html => w - - | web/w.html | - | 2/2
js=document.forms[0].words.value='said' => w - - | web/w.html | - | 2/2
back => a - typed | /one/a.html | /one/ | 1/2 (said a - -) || a - typed | /one/a.html | /one/ | 1/2
forward => w - said | web/w.html | - | 2/2 (said w - -) || w - said | web/w.html | - | 2/2
open=file://$two/b.html => b - - | /two/b.html | /two/ | 3/3
back => w - said | web/w.html | - | 2/3
back => a - typed | /one/a.html | /one/ | 1/3
reload => a - - | /one/a.html | /one/ | 1/3
js=document.forms[0].words.value='again' => a - - | /one/a.html | /one/ | 1/3
go=2 => b - - | /two/b.html | /two/ | 3/3
go=-2 => a - again | /one/a.html | /one/ | 1/3
STEPS
# What was typed is there again when the user comes back, also when the page was loaded anew in between.
# The addresses that a page gives itself belong together, also after the page came back in another process.
run pushes <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=history.pushState('two', '', '?2'); say() => a?2 two - | /one/a.html?2 | /one/ | 2/2
open=$web/w.html => w - - | web/w.html | - | 3/3
js=history.pushState('two', '', '?2'); say() => w?2 two - | web/w.html?2 | - | 4/4
go=-2 => a?2 two - | /one/a.html?2 | /one/ | 2/4
go=-1 => a - - same | /one/a.html | /one/ | 1/4
go=1 => a?2 two - same | /one/a.html?2 | /one/ | 2/4
go=2 => w?2 two - | web/w.html?2 | - | 4/4
go=-1 => w - - same | web/w.html | - | 3/4
STEPS
# The same in a new window of the next browser: nothing is there but what the history says.
run anew <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=document.forms[0].words.value='typed' => a - - | /one/a.html | /one/ | 1/1
open=$web/w.html => w - - | web/w.html | - | 2/2
back => a - typed | /one/a.html | /one/ | 1/2 (said a - -) || a - typed | /one/a.html | /one/ | 1/2
anew => a - typed | /one/a.html | /one/ | 1/2
forward => w - - | web/w.html | - | 2/2
anew => w - - | web/w.html | - | 2/2
back => a - typed | /one/a.html | /one/ | 1/2
STEPS
run ends <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
crash => ~.* \(the page's process ended\)
reload => a - - | /one/a.html | /one/ | 1/1
open=$web/w.html => w - - | web/w.html | - | 2/2
crash => ~.* \(the page's process ended\)
back => a - - | /one/a.html | /one/ | 1/2
crash => ~.* \(the page's process ended\)
forward => w - - | web/w.html | - | 2/2
crash => ~.* \(the page's process ended\)
reload => w - - | web/w.html | - | 2/2
STEPS
run restored <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
open=$web/w.html => w - - | web/w.html | - | 2/2
back => a - - | /one/a.html | /one/ | 1/2
restore => a - - | /one/a.html | /one/ | 1/2
forward => w - - | web/w.html | - | 2/2
restore => w - - same | web/w.html | - | 2/2
back => a - - | /one/a.html | /one/ | 1/2
STEPS
# A page asks for what it may not have: it leads nowhere, and nobody is ended for it.
run asks <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=location.href='file://$two/b.html' => a - - | /one/a.html | /one/ | 1/1
js=window.open('file://$two/b.html') => a - - | /one/a.html | /one/ | 1/1
js=const a = document.createElement('a'); a.href = 'file://$two/b.html'; a.target = '_blank'; document.body.append(a); a.click() => a - - | /one/a.html | /one/ | 1/1
js=document.body.append(Object.assign(document.createElement('iframe'), { src: 'file://$two/b.html' })) => a - - | /one/a.html | /one/ | 1/1
js=location.href='$web/w.html' => w - - | web/w.html | - | 2/2
js=location.href='file://$one/a.html' => w - - | web/w.html | - | 2/2
js=window.open('file://$one/a.html') => w - - | web/w.html | - | 2/2
back => a - - | /one/a.html | /one/ | 1/2
STEPS
# A place is as wide as the page's that was asked for, whatever the tab tried before.
run width <<STEPS
open=file://$one => ~.*\(did not load.*
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
open=file://$one/sub/c.html => c - - | /one/sub/c.html | /one/sub/ | 2/2
back => a - - | /one/a.html | /one/ | 1/2
js=location.href='sub/c.html' => c - - | /one/sub/c.html | /one/ | 2/2
open=file://$one/none.html => ~.*\(did not load.*
open=file://$one/sub/c.html => c - - | /one/sub/c.html | /one/sub/ | 3/3
STEPS
run blob <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=location.href=URL.createObjectURL(new Blob(['<title>own</title>'], { type: 'text/html' })) => own | blob: | /one/ | 2/2
back => a - - | /one/a.html | /one/ | 1/2
STEPS
# A load that never came leaves the page the item that it had.
run keeps <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=history.replaceState('kept', '', '?kept'); say() => a?kept kept - | /one/a.html?kept | /one/ | 1/1
js=location.replace('$web/none') => a?kept kept - | /one/a.html?kept | /one/ | 1/1 (did not load, 102)
crash => ~.* \(the page's process ended\)
reload => a?kept kept - | /one/a.html?kept | /one/ | 1/1
js=location.replace('$web/none') => a?kept kept - | /one/a.html?kept | /one/ | 1/1 (did not load, 102)
js=history.replaceState('more', '', '?more'); say() => a?more more - | /one/a.html?more | /one/ | 1/1
open=$web/w.html => w - - | web/w.html | - | 2/2
back => a?more more - | /one/a.html?more | /one/ | 1/2
STEPS
# And one that came keeps it: a later one that does not come gives back that page, not the one before it. The tab stands at the page that is there then: nothing
# lies before it, and the next page comes behind it.
other=${web/localhost/127.0.0.1} o='http://127\.0\.0\.1:[0-9]+'
run stays <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=location.replace('$web/once.html') => once - - | web/once.html | - | 1/1
open=$other/w.html => ~w - - \| $o/w\.html \| - \| 2/2
back => ~w - - \| $o/w\.html \| - \| 2/2 \(did not load, 102\)
back => ~w - - \| $o/w\.html \| - \| 2/2 \(did not load, 102\)
forward => ~w - - \| $o/w\.html \| - \| 2/2
open=$web/v.html => v - - | web/v.html | - | 3/3
back => ~w - - \| $o/w\.html \| - \| 2/3
forward => v - - | web/v.html | - | 3/3
STEPS
# The same where no other process was asked.
run stays-here <<STEPS
open=$web/v.html => v - - | web/v.html | - | 1/1
js=location.replace('$web/once-here.html') => once-here - - | web/once-here.html | - | 1/1
open=$web/w.html => w - - | web/w.html | - | 2/2
back => w - - | web/w.html | - | 2/2 (did not load, 102)
js=history.back() => w - - | web/w.html | - | 2/2 (did not load, 102)
forward => w - - | web/w.html | - | 2/2
open=$web/v.html => v - - | web/v.html | - | 3/3
back => w - - | web/w.html | - | 2/3
STEPS
# Back once more while the page before is still on its way.
run overtaken <<STEPS
open=$other/v.html => ~v - - \| $o/v\.html \| - \| 1/1
open=$web/once-slow.html => once-slow - - | web/once-slow.html | - | 2/2
open=$other/w.html => ~w - - \| $o/w\.html \| - \| 3/3
back!= => 
later!=700 => 
back => ~v - - \| $o/v\.html \| - \| 1/3( \(did not load, [0-9]+\))?
STEPS
# A page goes on while its user is on the way back from it: what it adds comes behind it, not in its place.
run adds-on <<STEPS
open=$web/once-on-slow.html => once-on-slow - - | web/once-on-slow.html | - | 1/1
open=$other/w.html => ~w - - \| $o/w\.html \| - \| 2/2
back!= => 
later!=700 => 
js!=history.pushState('on', '', '?on'); say() => 
later!=300 => 
stop => ~w\?on on - \| $o/w\.html\?on \| - \| 3/3( \(did not load, [0-9]+\))?
back => ~w - - same \| $o/w\.html \| - \| 2/3
js=history.pushState('more', '', '?more'); say() => ~w\?more more - \| $o/w\.html\?more \| - \| 3/3
STEPS
# The same when it is loaded once more: the entry that it adds then comes behind its own.
run reloads-on <<STEPS
open=$web/once-re-slow.html => once-re-slow - - | web/once-re-slow.html | - | 1/1
open=$other/w.html => ~w - - \| $o/w\.html \| - \| 2/2
back!= => 
later!=700 => 
reload => ~w - - \| $o/w\.html \| - \| 2/2( \(did not load, [0-9]+\))?
js=history.pushState('on', '', '?on'); say() => ~w\?on on - \| $o/w\.html\?on \| - \| 3/3
STEPS
# Its process ends while its user is on the way back within the same site: the entry that ended is still where the tab stands, and nothing lies behind it.
run ends-on <<STEPS
open=$web/once-end-slow.html => once-end-slow - - | web/once-end-slow.html | - | 1/1
open=$web/w.html => w - - | web/w.html | - | 2/2
back!= => 
later!=700 => 
crash => ~.* \| 2/2 .*\(the page's process ended\).*
go=1 => ~.* \| 2/2 .*\(nothing there\).*
reload => w - - | web/w.html | - | 2/2
STEPS
# And when it puts another page in its own place, one of another site and one of its own.
run replaces-on <<STEPS
open=$web/once-rp-slow.html => once-rp-slow - - | web/once-rp-slow.html | - | 1/1
open=$other/w.html => ~w - - \| $o/w\.html \| - \| 2/2
back!= => 
later!=700 => 
js=location.replace('$web/v.html') => ~v - - \| web/v.html \| - \| 2/2( \(did not load, [0-9]+\))?
STEPS
run replaces-here <<STEPS
open=$web/once-rh-slow.html => once-rh-slow - - | web/once-rh-slow.html | - | 1/1
open=$web/w.html => w - - | web/w.html | - | 2/2
back!= => 
later!=700 => 
js=location.replace('$web/v.html') => ~v - - \| web/v.html \| - \| 2/2( \(did not load, [0-9]+\))?
STEPS
# It comes into the place of another one just when its user goes back, and nothing comes from there.
run crosses <<STEPS
open=$web/once-cr.html => once-cr - - | web/once-cr.html | - | 1/1
open=$web/w.html => w - - | web/w.html | - | 2/2
js!=location.replace('$web/late-v.html') => 
later!=300 => 
back!= => 
later=3000 => ~(late-v|w) - - \| web/(late-v|w)\.html \| - \| 2/2.*
STEPS
# It goes on in itself while its user is on the way forward, and the list loses the entry that they are to come to.
run drops <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
open=$other/late-f.html => ~late-f - - \| $o/late-f\.html \| - \| 2/2
back => w - - | web/w.html | - | 1/2
forward!= => 
later!=200 => 
js!=location.hash = 'x' => 
later=2500 => ~late-f - - \| $o/late-f\.html \| - \| 3/3.*
back => ~w - - \| web/w\.html# \| - \| 2/3.*
forward => ~late-f - - \| $o/late-f\.html \| - \| 3/3.*
STEPS
# The same when nothing but the list knew the entry: a page that was loaded once more has no other to come from.
run drops-reload <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
open=$other/late-f.html => ~late-f - - \| $o/late-f\.html \| - \| 2/2
back => w - - | web/w.html | - | 1/2
reload => w - - | web/w.html | - | 1/2
forward!= => 
later!=200 => 
js!=location.hash = 'x' => 
later=2500 => ~late-f - - \| $o/late-f\.html \| - \| 3/3.*
back => ~w - - \| web/w\.html# \| - \| 2/3.*
forward => ~late-f - - \| $o/late-f\.html \| - \| 3/3.*
STEPS
# A page goes on to an address of its own while the one is on its way that takes its place: that one comes into the entry that it was to have, and the list stands there.
run replaces-push <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js!=location.replace('$other/late-v.html') => 
later!=200 => 
js!=history.pushState('pushed', '', '?p') => 
later=2500 => ~late-v - - \| $o/late-v\.html \| - \| 1/[12].*
forward => ~w\?p pushed - \| web/w\.html\?p \| - \| 2/2.*
back => ~late-v - - \| $o/late-v\.html \| - \| 1/2.*
STEPS
# What a page writes while the one is on its way that is to take its place stays when that one does not come.
run writes-on <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js!=location.replace('$other/late-none') => 
later!=200 => 
js!=history.replaceState('written', '', '') => 
later=2000 => ~w - - \| web/w\.html \| - \| 1/1.*
crash => ~.* \(the page's process ended\)
reload => w written - | web/w.html | - | 1/1
STEPS
# The ways out of a local page: by a script of its own, by one of an empty frame in it, and in its own place. Whose page asks is told in all of them, and to no website.
run goes-out <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=window.name = 'precious'; location.href = '$web/w.html' => ~w - - \| web/w\.html \| - \| [0-9]/[0-9]
open=file://$one/a.html => ~a - - \| /one/a\.html \| /one/ \| [0-9]/[0-9]
js=const frame = document.createElement('iframe'); frame.srcdoc = '<script>top.location.href = "$web/v.html"</' + 'script>'; document.body.append(frame) => ~v - - \| web/v\.html \| - \| [0-9]/[0-9].*
open=file://$one/a.html => ~a - - \| /one/a\.html \| /one/ \| [0-9]/[0-9]
js=location.replace('$web/w.html') => ~w - - \| web/w\.html \| - \| [0-9]/[0-9]
open=file://$one/a.html => ~a - - \| /one/a\.html \| /one/ \| [0-9]/[0-9]
js=setTimeout(() => location.replace('$web/v.html'), 100); setTimeout(say, 0, ' waits') => ~v - - \| web/v\.html \| - \| [0-9]/[0-9].*
STEPS
# A new process hears what the history keeps of a local page. Its user wants a website before that page has come: it does not run there.
run reloads-out <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=history.replaceState('precious', '', ''); say() => a precious - | /one/a.html | /one/ | 1/1
crash => ~.* \(the page's process ended\)
reload!= => 
open=$web/w.html => ~w - - \| web/w\.html \| - \| 2/2.*
STEPS
run restores-out <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=history.replaceState('precious', '', ''); say() => a precious - | /one/a.html | /one/ | 1/1
anew!= => 
open=$web/w.html => ~w - - \| web/w\.html \| - \| [12]/[12].*
STEPS
# All local pages have one origin. Each finds what itself has kept, for as long as its process lives, and nobody else's; a website finds its own again.
# A cache that lies in memory goes with its page, whoever's it is.
run stores <<STEPS
open=file://$one/stores.html => stores one: nothing | /one/stores.html | /one/ | 1/1
reload => stores one: session local base | /one/stores.html | /one/ | 1/1
open=file://$two/stores.html => stores two: nothing | /two/stores.html | /two/ | 2/2
open=$web/stores.html => stores localhost: nothing | web/stores.html | - | 3/3
open=$other/stores.html => ~stores 127\.0\.0\.1: nothing \| $o/stores\.html \| - \| 4/4
open=$web/stores.html => ~stores localhost: session local base( cache)? \| web/stores\.html \| - \| 5/5
STEPS
# Each reload starts with an empty memory cache. The page's new save must actually be readable and replaceable.
readback="document.title = '...'; caches.open('kept').then(async c => { const key = 'http://localhost/kept', read = async () => (await c.match(key)).text(); const first = await read(); await c.put(key, new Response('again')); document.title = first + ' then ' + await read(); }).catch(e => { document.title = e.name; })"
run reopens-cache <<STEPS
open=file://$one/stores.html => stores one: nothing | /one/stores.html | /one/ | 1/1
reload => stores one: session local base | /one/stores.html | /one/ | 1/1
js=$readback => one then again | /one/stores.html | /one/ | 1/1
reload => stores one: session local base | /one/stores.html | /one/ | 1/1
js=$readback => one then again | /one/stores.html | /one/ | 1/1
STEPS
# Nor does a website's frame in one local page find what it has kept in another.
frame="document.title = '...'; onmessage = event => { document.title = event.data; }; document.body.append(Object.assign(document.createElement('iframe'), { src: '$web/stores.html' }))"
run stores-frames <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=$frame => stores localhost: nothing | /one/a.html | /one/ | 1/1
js=$frame => stores localhost: session local base cache | /one/a.html | /one/ | 1/1
open=file://$two/b.html => b - - | /two/b.html | /two/ | 2/2
js=$frame => stores localhost: nothing | /two/b.html | /two/ | 2/2
STEPS
# Nor in another website's page what it keeps as a page of its own, and the other way round.
run stores-framed <<STEPS
open=$web/stores.html => stores localhost: nothing | web/stores.html | - | 1/1
open=$other/w.html => ~w - - \| $o/w\.html \| - \| 2/2
js=$frame => ~stores localhost: nothing \| $o/w\.html \| - \| 2/2
js=$frame => ~stores localhost: session local base cache \| $o/w\.html \| - \| 2/2
open=$web/stores.html => ~stores localhost: session local base( cache)? \| web/stores\.html \| - \| 3/3
STEPS
# What a browser has on the disk of a website's answers is for the website that asked: another one has the same address asked for anew, and keeps that for itself. The
# first one finds its own again, in a process that has never seen it.
counted="document.title = '...'; fetch('$web/counted').then(answer => answer.text()).then(n => { document.title = 'asked ' + n; }, error => { document.title = error; })"
run remembers <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=$counted => asked 1 | web/w.html | - | 1/1
open=$other/w.html => ~w - - \| $o/w\.html \| - \| 2/2
js=$counted => ~asked 2 \| $o/w\.html \| - \| 2/2
js=$counted => ~asked 2 \| $o/w\.html \| - \| 2/2
open=$web/v.html => v - - | web/v.html | - | 3/3
js=$counted => asked 1 | web/v.html | - | 3/3
js=document.title='...'; setTimeout(() => fetch('/forget-cache').then(() => { document.title = 'cleared'; }), 1200) => cleared | web/v.html | - | 3/3
open=$other/v.html => ~v - - \| $o/v\.html \| - \| 4/4
js=$counted => ~asked 2 \| $o/v\.html \| - \| 4/4
open=$web/w.html => w - - | web/w.html | - | 5/5
js=$counted => asked 3 | web/w.html | - | 5/5
js=$counted => asked 3 | web/w.html | - | 5/5
open=$other/w.html => ~w - - \| $o/w\.html \| - \| 6/6
js=document.title='...'; fetch('$web/counted-page.html').then(r => r.text()).then(t => { document.title = new DOMParser().parseFromString(t, 'text/html').title; }) => ~page 1 \| $o/w\.html \| - \| 6/6
open=$web/counted-page.html => page 2 | web/counted-page.html | - | 7/7
open=$other/v.html => ~v - - \| $o/v\.html \| - \| 8/8
open=$web/counted-page.html => page 2 | web/counted-page.html | - | 9/9
js=document.title='...'; fetch('/counted?quick').then(r => r.text()).then(n => fetch('/forget-cache').then(() => { document.title = 'cleared after ' + n; })) => cleared after 4 | web/counted-page.html | - | 9/9
open=$other/v.html => ~v - - \| $o/v\.html \| - \| 10/10
js=$counted => ~asked 2 \| $o/v\.html \| - \| 10/10
open=$web/v.html => v - - | web/v.html | - | 11/11
js=document.title='...'; setTimeout(() => fetch('/counted?quick').then(r => r.text()).then(n => { document.title = 'asked ' + n; }), 1200) => asked 5 | web/v.html | - | 11/11
js=document.title='...'; fetch('/counted?quick').then(r => r.text()).then(n => { document.title = 'asked ' + n; }) => asked 5 | web/v.html | - | 11/11
STEPS
# One clearing runs, for another port of the site, and the one of all that this site has comes meanwhile: it is not forgotten.
run clears-in-turn <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=${counted/counted/count-turn} => asked 1 | web/w.html | - | 1/1
js=document.title='...'; (async () => { for (let i=0; i<1500; i+=50) await Promise.all(Array.from({length:50},async (_,n) => (await fetch('/filler?turn' + (i+n))).text())); document.title='filled'; })().catch(e => { document.title=e.name; }) => filled | web/w.html | - | 1/1
later=4000 => filled | web/w.html | - | 1/1
open=$web/v.html => v - - | web/v.html | - | 2/2
js=${counted/counted/count-turn} => asked 1 | web/v.html | - | 2/2
js=document.title='...'; (async () => { const part=fetch('http://localhost:$port2/forget-cache?part'); await new Promise(done => setTimeout(done, 10)); const all=fetch('/forget-cache?all'); document.title='cleared ' + (await Promise.all([part, all])).filter(r => r.ok).length; })().catch(e => { document.title=e.name; }) => cleared 2 | web/v.html | - | 2/2
open=$web/w.html => w - - | web/w.html | - | 3/3
js=${counted/counted/count-turn} => asked 2 | web/w.html | - | 3/3
STEPS
# Overlapping clears have to finish before the site asks again. The other site keeps its answer.
run clears-together <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=${counted/counted/batch-counted} => asked 1 | web/w.html | - | 1/1
open=$other/w.html => ~w - - \| $o/w\.html \| - \| 2/2
js=${counted/counted/batch-counted} => ~asked 2 \| $o/w\.html \| - \| 2/2
open=$web/v.html => v - - | web/v.html | - | 3/3
js=${counted/counted/batch-counted} => asked 1 | web/v.html | - | 3/3
js=document.title='...'; (async () => { for (let i=0; i<1500; i+=50) await Promise.all(Array.from({length:50},async (_,n) => (await fetch('/filler?' + (i+n))).text())); document.title='filled'; })().catch(e => { document.title=e.name; }) => filled | web/v.html | - | 3/3
later=4000 => filled | web/v.html | - | 3/3
js=document.title='...'; Promise.all([1,2,3,4].map(n => fetch('/forget-cache?clear=' + n))).then(a => { document.title = 'cleared ' + a.filter(r => r.ok).length; }) => cleared 4 | web/v.html | - | 3/3
open=$other/v.html => ~v - - \| $o/v\.html \| - \| 4/4
js=${counted/counted/batch-counted} => ~asked 2 \| $o/v\.html \| - \| 4/4
open=$web/w.html => w - - | web/w.html | - | 5/5
js=${counted/counted/batch-counted} => asked 3 | web/w.html | - | 5/5
STEPS
# The second server has a counter of its own. Two separate local documents ask at the same address.
run counted-local <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=${counted/$port/$port2} => asked 1 | /one/a.html | /one/ | 1/1
open=file://$two/b.html => b - - | /two/b.html | /two/ | 2/2
js=${counted/$port/$port2} => asked 2 | /two/b.html | /two/ | 2/2
STEPS
# A worker that pages share is found by its origin, its address and its name. Local pages have none, a website has.
joins="document.title = '...'; const worker = new SharedWorker('data:text/javascript,' + encodeURIComponent('let n = 0; onconnect = event => event.ports[0].postMessage(++n)'), 'count'); worker.onerror = () => { document.title = 'no worker'; }; worker.port.onmessage = event => { document.title = 'joined as ' + event.data; }"
run shares <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=$joins => no worker | /one/a.html | /one/ | 1/1
open=$web/w.html => w - - | web/w.html | - | 2/2
js=$joins => joined as 1 | web/w.html | - | 2/2
STEPS
run sandbox-worker <<STEPS
open=$web/sandbox.html => sandbox | web/sandbox.html | - | 1/1
js=$joins => no worker | web/sandbox.html | - | 1/1
STEPS
# Two windows join one counter. A second script asks for a different embedder policy.
counter="document.title = '...'; window.counter = new SharedWorker('/counter.js'); (window.counters ??= []).push(counter); counter.onerror = () => { document.title = 'failed'; }; counter.port.onmessage = e => { document.title = 'visitor ' + e.data; }"
run shared-counter <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=$counter => visitor 1 | web/w.html | - | 1/1
windows= => visitor 1 | web/w.html | - | 1/1
js=window.other = window.open('$web/v.html') => visitor 1 | web/w.html | - | 1/1
window=1 => v - - | web/v.html | - | 1/1
js=$counter => visitor 2 | web/v.html | - | 1/1
js=${counter/counter.js/counter-corp.js} => visitor 1 | web/v.html | - | 1/1
window=0 => visitor 1 | web/w.html | - | 1/1
js=$counter => visitor 3 | web/w.html | - | 1/1
STEPS
# A dedicated shared worker host ends with its network process.
run restarts-shared <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=${counter/counter.js/counter-corp.js} => visitor 1 | web/w.html | - | 1/1
hosts => visitor 1 | web/w.html | - | 1/1 (worker hosts 1)
network => visitor 1 | web/w.html | - | 1/1
open=$web/v.html => v - - | web/v.html | - | 2/2
hosts => v - - | web/v.html | - | 2/2 (worker hosts 0)
STEPS
# The page leaves while the shared worker is starting. No other window keeps it alive.
run leaves-shared <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=window.counter = new SharedWorker('/counter-corp.js?1'); fetch('/after-worker?1').then(() => { location.href = '/v.html?after-worker=1'; }) => v?after-worker=1 - - | web/v.html?after-worker=1 | - | 2/2
open=http://f1.localhost:$port/w.html => ~w - - \| http://f1[.]localhost:$port/w\.html \| - \| 3/3
js=window.counter = new SharedWorker('/counter-corp.js?15'); fetch('/after-worker?15').then(() => { location.href = '/v.html?after-worker=15'; }) => ~v\?after-worker=15 - - \| http://f1[.]localhost:$port/v\.html\?after-worker=15 \| - \| 4/4
open=http://f2.localhost:$port/w.html => ~w - - \| http://f2[.]localhost:$port/w\.html \| - \| 5/5
js=window.counter = new SharedWorker('/counter-corp.js?40'); fetch('/after-worker?40').then(() => { location.href = '/v.html?after-worker=40'; }) => ~v\?after-worker=40 - - \| http://f2[.]localhost:$port/v\.html\?after-worker=40 \| - \| 6/6
later=10000 => ~v\?after-worker=40 - - \| http://f2[.]localhost:$port/v\.html\?after-worker=40 \| - \| 6/6
hosts => ~v\?after-worker=40 - - \| http://f2[.]localhost:$port/v\.html\?after-worker=40 \| - \| 6/6 \(worker hosts 0\)
STEPS
# See the dedicated shared worker host before the last page leaves it.
run idle-shared <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=${counter/counter.js/counter-corp.js} => visitor 1 | web/w.html | - | 1/1
hosts => visitor 1 | web/w.html | - | 1/1 (worker hosts 1)
js=location.href = '/v.html' => v - - | web/v.html | - | 2/2
later=10000 => v - - | web/v.html | - | 2/2
hosts => v - - | web/v.html | - | 2/2 (worker hosts 0)
STEPS
# A second website keeps the requesting process open while the installation has no client.
run idle-install <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
windows= => w - - | web/w.html | - | 1/1
js=window.other = window.open('$other/v.html') => w - - | web/w.html | - | 1/1
js=document.title='...'; navigator.serviceWorker.register('/waits.js?alone').then(r => { document.title=r.installing.state; }) => installing | web/w.html | - | 1/1
hosts => installing | web/w.html | - | 1/1 (worker hosts 1)
js=location.href = '$other/w.html' => ~w - - \| $o/w\.html \| - \| 2/2
later=70000 => ~w - - \| $o/w\.html \| - \| 2/2
hosts => ~w - - \| $o/w\.html \| - \| 2/2 \(worker hosts 0\)
STEPS
run named-localhost <<STEPS
open=http://a.localhost:$port/w.html => w - - | http://a.localhost:$port/w.html | - | 1/1
STEPS
# Keep four workers with a different embedder policy in four independent windows.
first="document.title='...'; navigator.serviceWorker.register('/first.js').then(() => navigator.serviceWorker.ready).then(() => { document.title='ready'; })"
second="document.title='...'; navigator.serviceWorker.register('/waits.js?second').then(r => { const w = r.installing; w.onstatechange = () => { if (w.state === 'installed') document.title='waiting'; }; w.postMessage('go'); })"
run activates-again <<STEPS
open=http://a.localhost:$port/w.html => w - - | http://a.localhost:$port/w.html | - | 1/1
js=${counter/counter.js/counter-corp.js} => visitor 1 | http://a.localhost:$port/w.html | - | 1/1
tab=http://b.localhost:$port/w.html => w - - | http://b.localhost:$port/w.html | - | 1/1
js=${counter/counter.js/counter-corp.js} => visitor 1 | http://b.localhost:$port/w.html | - | 1/1
tab=http://c.localhost:$port/w.html => w - - | http://c.localhost:$port/w.html | - | 1/1
js=${counter/counter.js/counter-corp.js} => visitor 1 | http://c.localhost:$port/w.html | - | 1/1
tab=http://d.localhost:$port/w.html => w - - | http://d.localhost:$port/w.html | - | 1/1
js=${counter/counter.js/counter-corp.js} => visitor 1 | http://d.localhost:$port/w.html | - | 1/1
hosts => visitor 1 | http://d.localhost:$port/w.html | - | 1/1 (worker hosts 4)
tab=$web/w.html => w - - | web/w.html | - | 1/1
js=$first => ready | web/w.html | - | 1/1
reload => w - - | web/w.html | - | 1/1
js=$second => waiting | web/w.html | - | 1/1
crash => ~.* \(the page's process ended\)
later!=3000 => wait
open=$web/v.html => v - - | web/v.html | - | 2/2
js=document.title='...'; fetch('/active-check').then(r => r.text()).then(t => { document.title=t; }) => second active | web/v.html | - | 2/2
STEPS
# The older window hosts the installation requested by the newer one. Another job of the same scope must settle.
run installs-again <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=$first => ready | web/w.html | - | 1/1
tab=$web/v.html => v - - | web/v.html | - | 1/1
js=document.title='...'; navigator.serviceWorker.register('/waits.js').then(r => { document.title=r.installing.state; }) => installing | web/v.html | - | 1/1
window=0 => ready | web/w.html | - | 1/1
crash => ~.* \(the page's process ended\)
window=1 => installing | web/v.html | - | 1/1
js=document.title='...'; navigator.serviceWorker.register('/waits.js?again').then(r => { const w = r.installing; w.onstatechange = () => { if (w.state === 'installed') document.title='installed again'; }; w.postMessage('go'); }) => installed again | web/v.html | - | 1/1
STEPS
# The newer window asks for installation, then leaves. The older window still hosts the worker.
run installs-without-page <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=$first => ready | web/w.html | - | 1/1
tab=$web/v.html => v - - | web/v.html | - | 1/1
js=document.title='...'; navigator.serviceWorker.register('/waits.js?continue').then(r => { document.title=r.installing.state; }) => installing | web/v.html | - | 1/1
crash => ~.* \(the page's process ended\)
window=0 => ready | web/w.html | - | 1/1
js=document.title='...'; navigator.serviceWorker.getRegistration().then(r => { const w=r.installing; w.onstatechange = () => { if (w.state === 'activated') document.title = 'finished without page'; }; w.postMessage('go'); }).catch(e => { document.title=e.name; }) => finished without page | web/w.html | - | 1/1
STEPS
# The worker is evaluating its script in the first window's process when the requester leaves.
run leaves-during-start <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=$first => ready | web/w.html | - | 1/1
tab=$web/v.html => v - - | web/v.html | - | 1/1
js=document.title='...'; navigator.serviceWorker.register('/start-worker.js?start').catch(e=>{document.title=e.name;}); fetch('/startup-observed').then(r=>r.text()).then(s=>{document.title=s;}) => starting | web/v.html | - | 1/1
crash => ~.* \(the page's process ended\)
window=0 => ready | web/w.html | - | 1/1
js=document.title='...'; (async () => { await fetch('/startup-go'); for (let i=0;i<100;++i) { const w=(await navigator.serviceWorker.getRegistration()).active; if (w?.scriptURL.endsWith('?start') && w.state==='activated') { document.title='started without page'; return; } await new Promise(done=>setTimeout(done,50)); } document.title='no activation'; })() => started without page | web/w.html | - | 1/1
STEPS
# Hold settlement of the requesting window's registration promise. The host can finish after the window goes.
run leaves-before-reply <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=$first => ready | web/w.html | - | 1/1
tab=$web/v.html => v - - | web/v.html | - | 1/1
js=document.title='...'; (async () => { const registration=await navigator.serviceWorker.getRegistration(); window.registration=registration; registration.then=resolve=>{ window.resumeRegistration=resolve; document.title='reply pending'; }; await navigator.serviceWorker.register('/start-worker.js?reply'); document.title='already settled'; })().catch(e=>{document.title=e.name;}) => reply pending | web/v.html | - | 1/1
crash => ~.* \(the page's process ended\)
window=0 => ready | web/w.html | - | 1/1
js=document.title='...'; (async () => { for (let i=0;i<100;++i) { const w=(await navigator.serviceWorker.getRegistration()).active; if (w?.scriptURL.endsWith('?reply') && w.state==='activated') { document.title='finished after departure'; return; } await new Promise(done=>setTimeout(done,50)); } document.title='no activation'; })() => finished after departure | web/w.html | - | 1/1
STEPS
# The active worker requests its own update. The new installation lasts longer than the old worker's idle delay.
run updates-without-page <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; navigator.serviceWorker.onmessage = e => { document.title=e.data; }; navigator.serviceWorker.register('/updates.js?' + Date.now()).then(() => navigator.serviceWorker.ready).then(r => r.active.postMessage('update')).catch(e => { document.title = e.name; }) => updating | web/w.html | - | 1/1
open=$other/v.html => ~v - - \| $o/v\.html \| - \| 2/2
later=25000 => ~v - - \| $o/v\.html \| - \| 2/2
open=$web/w.html => w - - | web/w.html | - | 3/3
js=document.title='...'; fetch('/which-update').then(r => r.text()).then(t => { document.title=t; }) => second active | web/w.html | - | 3/3
STEPS
# The worker that has asked for its own update holds the new one as soon as it is answered, and that one goes on to waiting. The engine that plant.py has been over
# brings the new worker's states 0.7 seconds late.
run updates-at-once <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const s=navigator.serviceWorker, claimed=new Promise(done => { s.oncontrollerchange=done; }); s.onmessage=e => { document.title=e.data; }; await s.register('/answers.js?late-' + Date.now()); await claimed; s.controller.postMessage('update'); })().catch(e => { document.title=e.name; }) => installing at once, then waiting | web/w.html | - | 1/1
STEPS
# A page that asks for the same.
run updates-from-page <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const s=navigator.serviceWorker, claimed=new Promise(done => { s.oncontrollerchange=done; }), name='page-' + Date.now(), r=await s.register('/answers.js?' + name); await claimed; await fetch('/start-update?' + name); const w=(await r.update()).installing; for (let i=0; i<200 && (r.installing || !r.waiting); ++i) await new Promise(done => setTimeout(done, 20)); document.title=(w ? 'installing at once' : 'nothing yet')+', then '+(r.waiting && r.waiting === w ? 'waiting' : 'other'); })().catch(e => { document.title=e.name; }) => installing at once, then waiting | web/w.html | - | 1/1
STEPS
# The response is delivered after the worker has sent its message. The new page must be able to answer over the port.
run greeted <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; navigator.serviceWorker.register('/greeting.js').then(() => navigator.serviceWorker.ready).then(() => { document.title = 'ready'; }) => ready | web/w.html | - | 1/1
open=$web/greeted.html => worker heard hello from page | web/greeted.html | - | 2/2
STEPS
# And when it is left for a new address: it is kept under its own entry, and comes back as it was.
run leaves-on <<STEPS
open=$web/once-lv-slow.html => once-lv-slow - - | web/once-lv-slow.html | - | 1/1
open=$other/w.html => ~w - - \| $o/w\.html \| - \| 2/2
js=window.wasHere = 1; say(' marked') => ~w - - marked \| $o/w\.html \| - \| 2/2
forget!= => 
back!= => 
later!=700 => 
open=$web/v.html => ~v - - \| web/v\.html \| - \| 3/3( \(did not load, [0-9]+\))?
back => ~w - - \| $o/w\.html \| - \| 2/3 \(said w - - marked\)
js=say(window.wasHere ? ' kept' : ' anew') => ~w - - kept \| $o/w\.html \| - \| 2/3
STEPS
run library <<STEPS
open=file://$HOME/taken.html?loads#path=beside.js&path=lib/other.js&path=lib/webkit/own.js => loads: read read refused | /home/taken.html?loads# | /home/ | 1/1
STEPS
choice="(() => { const i = document.createElement('input'); i.type = 'file'; i.onchange = async () => { window.chosen = i.files[0]; document.title = await i.files[0].text().catch(error => error.name); }; i.click(); })()"
run chooses <<STEPS
choose=$one/chosen.txt => ~.*
open=$web/w.html => w - - | web/w.html | - | 1/1
js=$choice => chosen | web/w.html | - | 1/1
network => chosen | web/w.html | - | 1/1
js=structuredClone(chosen).text().then(text => { document.title = 'still ' + text; }, error => { document.title = error.name; }) => still chosen | web/w.html | - | 1/1
js=$choice => chosen | web/w.html | - | 1/1
open=file://$two/b.html => b - - | /two/b.html | /two/ | 2/2
js=$choice => chosen | /two/b.html | /two/ | 2/2
STEPS
run frames <<STEPS
open=$L?frames => frames: second | /one/taken.html?frames | /one/ | 2/2
js=history.replaceState({ ...history.state, word: 7 }, '', location.href); document.title = 'marked' => marked | /one/taken.html?frames | /one/ | 2/2
open=$web/w.html => w - - | web/w.html | - | 3/3
back => frames: second | /one/taken.html?frames | /one/ | 2/3 (said marked) || frames: second | /one/taken.html?frames | /one/ | 2/3
js=document.title = 'marked ' + history.state.word => marked 7 | /one/taken.html?frames | /one/ | 2/3
STEPS
run revokes <<STEPS
open=$L?revokes => revokes: shown | /one/taken.html?revokes | /one/ | 1/1
STEPS
run floods <<STEPS
open=$L?floods#to=$two/b.html => ~.*\(the page's process ended\).*
STEPS
run weighs <<STEPS
open=$L?weighs#to=$two/b.html => weighs: all were taken | /one/taken.html?weighs# | /one/ | 1/1
STEPS
# The network's process says that a service worker sends a page somewhere.
run worker <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
worker=$web/v.html => v - - | web/v.html | - | 2/2 (the worker sent it there)
open=file://$one/a.html => a - - | /one/a.html | /one/ | 3/3
worker=$web/v.html => a - - | /one/a.html | /one/ | 3/3 (the worker was refused)
worker=javascript:document.title='ran' => a - - | /one/a.html | /one/ | 3/3 (the worker was refused)
STEPS

# From here on the websites are taken over. The local page before them was opened by the user.
for w in rewrites adds commits redirects; do run "$w" --taken <<STEPS
open=$L?came => came: here | /one/taken.html?came | /one/ | 1/1
open=$web/taken.html?$w#$its => $w: sent | web/taken.html?came# | - | $([ $w = adds ] && echo 3/3 || echo 2/2)
open=$web/w.html => w - - | web/w.html | - | $([ $w = adds ] && echo 4/4 || echo 3/3)
back => came: here | web/taken.html?came# | - | $([ $w = adds ] && echo 3/4 || echo 2/3) (said $w: sent) || came: here | web/taken.html?came# | - | $([ $w = adds ] && echo 3/4 || echo 2/3)
STEPS
done
for w in script part open start moved sent-on; do run "says-$w" --taken <<STEPS
open=$L?came => came: here | /one/taken.html?came | /one/ | 1/1
open=$web/taken.html?says#by=$w&$its => $(case $w in script | part | open) echo "says: sent | web/taken.html?came# | - | 2/2";; start) echo "says: sent | web/taken.html?says# | - | 2/2 (did not load, 102)";; moved | sent-on) echo '~says: sent \| web/slowp* \| - \| 2/2 \(goes on\)';; esac)
STEPS
done
run late --taken <<STEPS
open!=file://$two/b.html => 
open=$web/taken.html?goes#port=$port&to=$two/b.html => goes: stayed | web/taken.html?goes# | - | 1/1 (did not load, 102)
STEPS
# The leave to show a local page is for the load that it was given for: that one brings an item of its own, and leaves the website's where it is.
run overtakes --taken <<STEPS
open=$web/taken.html?overtakes#port=$port&to=$two/b.html => ~overtakes: ready \| web/taken\.html\?overtakes# \| - \| 1/1.*
js!=begin() => 
open=file://$two/b.html => ~b - - \| /two/b\.html \| /two/ \| 2/2.*
STEPS
run counts --taken <<STEPS
open=$L?leads#then=counts&$its => counts: sent | web/taken.html?came# | - | 2/2
back => leads: here | /one/taken.html?leads# | /one/ | 1/2
forward => came: here | web/taken.html?came# | - | 2/2 (said counts: sent) || came: here | web/taken.html?came# | - | 2/2
STEPS
run lends --taken <<STEPS
open=$L?makes#then=lends&$its => lends: sent | web/taken.html?came# | - | 2/2
back => makes: registered | /one/taken.html?makes# | /one/ | 1/2
forward => came: here | web/taken.html?came# | - | 2/2 (said lends: sent) || came: here | web/taken.html?came# | - | 2/2
STEPS
# The user leaves the website's page for a local one that cannot be loaded, and goes back to an item that names a Blob: the process that was for the local
# one does not show it, and does not even ask for it.
run lends-late --taken <<STEPS
open=$L?makes#then=relends&$its => relends: sent | web/taken.html?came# | - | 2/2
crash => ~.* \(the page's process ended\)
open=file://$two/none.html => ~.*\(did not load.*
go=0 => ~\s*\| about:blank \| /two/ \| 2/2 \(did not load, 101\)
STEPS
# A Blob's name is the one of its page, and nobody gives it to another: neither while it lives nor when its page has ended.
run names --taken <<STEPS
open=$L?shows#then=names&$its => names: sent | web/taken.html?names# | - | 2/2
back => ~its own \| blob: \| /one/ \| 2/2.* || shows: here | /one/taken.html?shows# | /one/ | 1/2
STEPS
# Nor to the page that comes back when that Blob was in a frame of it. What the website has registered lasts as long as its process.
run takes --taken <<STEPS
open=$L?blobs#then=takes&$its => takes: sent | web/taken.html?takes# | - | 2/2
holds!= => 
back => blobs: its own | /one/taken.html?blobs# | /one/ | 1/2 || blobs: nothing | /one/taken.html?blobs# | /one/ | 1/2
STEPS
# Nor while its page is there: the website has it go first, and the page shows it again.
run swaps --taken <<STEPS
open=$L?blobs#then=swaps&$its => swaps: sent | web/taken.html?swaps# | - | 2/2
holds!= => 
back => blobs: its own | /one/taken.html?blobs# | /one/ | 1/2 || blobs: nothing | /one/taken.html?blobs# | /one/ | 1/2
js=again() => ~blobs: its own again \| .* || ~blobs: nothing again \| .*
STEPS
# Nor does anybody make one of his own out of it, or send it along, while its page is kept.
run copies --taken <<STEPS
open=$L?shows#then=copies&$its => copies: nothing | web/taken.html?copies# | - | 2/2
STEPS
run sends --taken <<STEPS
open=$L?shows#then=sends&$its => sends: its own answered, another's silence | web/taken.html?sends# | - | 2/2
STEPS
# The same by the way that every load takes.
run sends-loads --taken <<STEPS
open=$L?shows#then=sends&by=ScheduleResourceLoad&$its => sends: its own answered, another's refused | web/taken.html?sends# | - | 2/2
STEPS
# The way back has a number, and the page that is left hears it: it asks for another address by it, or says that nothing has come of it.
run intrudes --taken <<STEPS
open=$L?leads#then=intrudes&$its => ~intrudes: sent \| web/taken\.html\?.*# \| - \| 2/2
back => leads: here | /one/taken.html?leads# | /one/ | 1/2
STEPS
# A website names the origin that all local pages have, and asks for what one of them has kept in this tab.
run joins --taken <<STEPS
open=$L?stores#$its => ~joins: nothing \| web/taken\.html\?joins# \| - \| 2/2.*
STEPS
# What the pages of an origin say to each other by a channel is for them. A page says it all the time while it is left, and the next one, in a process of its own, names that origin.
talks="const channel = new BroadcastChannel('talk'); onpagehide = () => { const end = performance.now() + 900; for (let now, next = 0; (now = performance.now()) < end;) if (now > next) { channel.postMessage('secret'); next = now + 5; } }; document.title = 'talks'"
run listens --taken <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
js=$talks => talks | /one/a.html | /one/ | 1/1
open=$other/taken.html?listens#named=local&$its => ~listens: nobody \| $o/taken\.html\?listens# \| - \| 2/2
STEPS
run listens-locally --taken <<STEPS
open=$web/stores.html => stores localhost: nothing | web/stores.html | - | 1/1
js=$talks => talks | web/stores.html | - | 1/1
open=$L?listens#$its => listens: nobody | /one/taken.html?listens# | /one/ | 2/2
STEPS
# Anybody names a website, and asks for what that one keeps as a page of its own. A frame of that site in the page does not help.
for w in pries embeds; do framed=; [ $w = pries ] || framed="&framed=1"
run "$w" --taken <<STEPS
open=$web/stores.html => stores localhost: nothing | web/stores.html | - | 1/1
open=$other/taken.html?pries#$its$framed => ~pries: its own, nobody else's \| $o/taken\.html\?pries# \| - \| 2/2
STEPS
run "$w-locally" --taken <<STEPS
open=$web/stores.html => stores localhost: nothing | web/stores.html | - | 1/1
open=$L?pries#$its$framed => pries: its own, nobody else's | /one/taken.html?pries# | /one/ | 2/2
STEPS
done
# A website's host carried by an address that is no website's (about://host/) gives the process nothing: it does not then count as having gone to that site.
run pries-about <<STEPS
open=$other/w.html => ~.*
open=about://localhost/ => ~.*about://localhost/.*
granted=https://localhost/ => ~.*\(not granted\)
STEPS
run pries-data <<STEPS
open=$other/w.html => ~.*
open=data://localhost/,x => ~.*
granted=https://localhost/ => ~.*\(not granted\)
STEPS
run pries-about-locally <<STEPS
open=file://$one/a.html => ~.*
open=about://localhost/ => ~.*about://localhost/.*
granted=https://localhost/ => ~.*\(not granted\)
STEPS
# A process is for one website. The way to it leads over another one, in a process that has shown nothing yet; then that one is opened, and is not shown by the
# process of before.
run crosses-over --taken <<STEPS
open=$web/stores.html => stores localhost: nothing | web/stores.html | - | 1/1
crash => ~.* \(the page's process ended\)
open=$web/over/taken.html?pries#$its => ~pries: its own, nobody else's \| $o/taken\.html\?pries# \| - \| 2/2
mark!= => 
open=file://$one/b.html => b - - | /one/b.html | /one/ | 3/3
open=$web/w.html => w - - | web/w.html | - | 4/4
marked= => w - - | web/w.html | - | 4/4 (another process)
STEPS
# Windows that hold each other share a process. What their user opens in one of them parts it from the other.
run parts <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
windows!= => 
js=window.other = window.open('$web/v.html') => w - - | web/w.html | - | 1/1
mark!= => 
window=1 => v - - | web/v.html | - | 1/1
marked= => v - - | web/v.html | - | 1/1 (the process of before)
js=location.href = '$other/w.html' => ~w - - \| $o/w\.html \| - \| 2/2
marked= => ~w - - \| $o/w\.html \| - \| 2/2 \(the process of before\)
open=$web/v.html => v - - | web/v.html | - | 3/3
marked= => v - - | web/v.html | - | 3/3 (another process)
STEPS
# A frame of another website opens a window and writes into it. The window has the frame's address then, says the page's process, and nobody is ended for that.
cat > writes.html <<'PAGE'
<!DOCTYPE html><title>writes</title><script>onmessage = () => { const page = window.open('', 'written'); page.document.open(); page.document.write('<!DOCTYPE html><title>written</title>'); page.document.close(); };</script>
PAGE
run writes <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
windows!= => 
js=window.inner = document.body.appendChild(Object.assign(document.createElement('iframe'), { src: '$other/writes.html' })) => w - - | web/w.html | - | 1/1
js=inner.contentWindow.postMessage('go', '*') => w - - | web/w.html | - | 1/1
window=1 => ~written \| about:blank \| - \| ./.
STEPS
# A local page opens a website in a window of its own, and that one's process does not hear who did.
run opens <<STEPS
open=file://$one/a.html => a - - | /one/a.html | /one/ | 1/1
windows!= => 
js=window.other = window.open('$web/w.html') => a - - | /one/a.html | /one/ | 1/1
window=1 => w - - | web/w.html | - | 1/1
STEPS
# What a browser keeps in memory alone has an end, 64 MB for all of a page's stores together: what lies there counts, not how often something was written.
cat > fills.html <<'PAGE'
<!DOCTYPE html><title>...</title><script>
const piece = size => new Uint8Array(size << 20), later = milliseconds => new Promise(done => setTimeout(done, milliseconds));
(async () => {
    const named = name => new Promise((done, fail) => { const open = indexedDB.open(name, 1); open.onupgradeneeded = () => open.result.createObjectStore('fill'); open.onsuccess = () => done(open.result); open.onerror = () => fail(open.error); });
    const change = (base, act) => new Promise((done, fail) => { const all = base.transaction('fill', 'readwrite'); act(all.objectStore('fill')); all.oncomplete = done; all.onabort = () => fail(all.error); });
    const base = await named('fill'), other = await named('other'), put = (base, key) => change(base, store => store.put(piece(1), key));
    const upTo = async (most, act) => { let n = 0; try { for (; n < most; n++) await act(n); } catch (error) { return [n, error.name]; } return [n, 'nothing']; };
    const [again] = await upTo(100, () => put(base, 0)), [gone] = await upTo(40, n => put(base, n + 1));
    await change(base, store => store.clear());
    const [kept, why] = await upTo(80, n => put(other, n));
    const [, cache] = await upTo(1, async () => (await caches.open('fill')).put('http://localhost/fill', new Response(piece(8))));
    sessionStorage.setItem('fill', 'x'.repeat(2 << 20)); await later(500);
    document.title = `fills: ${again} times the same, ${gone} that went, ${kept > 50 && kept < 64 ? 'then up to the end' : `then ${kept}`}: ${why}, ${cache}, ${sessionStorage.getItem('fill') ? 'and more in the tab' : 'nothing more in the tab'}`;
})().catch(error => { document.title = `fills: ${error}`; });
</script>
PAGE
cp fills.html one/
full="fills: 100 times the same, 40 that went, then up to the end: QuotaExceededError, QuotaExceededError, nothing more in the tab"
run fills <<STEPS
open=file://$one/fills.html => $full | /one/fills.html | /one/ | 1/1
STEPS
run fills-website <<STEPS
open=$web/fills.html => $full | web/fills.html | - | 1/1
STEPS
# An index is as large as its keys, which lie in memory with the records; a page cannot make many of them for nothing. Nor is a said
# size believed for what the cache keeps: it is charged the real size that it holds in memory, the address and the words along with it.
cat > one/fills-index.html <<'PAGE'
<!DOCTYPE html><title>...</title><script>
const big = 'x'.repeat(1 << 20), records = 20, indexes = 4;
const open = (name, version, upgrade) => new Promise((done, fail) => {
    const request = indexedDB.open(name, version);
    // The failed open reports AbortError. Keep the upgrade transaction for its specific error.
    let transaction;
    if (upgrade) request.onupgradeneeded = () => {
        transaction = request.transaction;
        upgrade(request.result, transaction);
    };
    request.onsuccess = () => done(request.result);
    request.onerror = () => fail(transaction?.error || request.error || new Error('open'));
    request.onblocked = () => fail(new Error('blocked'));
});
(async () => {
    const base = await open('fill', 1, db => db.createObjectStore('s', { keyPath: 'id' }));
    await new Promise((done, fail) => {
        const all = base.transaction('s', 'readwrite'), store = all.objectStore('s');
        for (let i = 0; i < records; i++) store.put({ id: i, idx: big });
        all.oncomplete = done; all.onabort = () => fail(all.error);
    });
    base.close();
    const indexed = await open('fill', 2, (db, all) => all.objectStore('s').createIndex('small', 'id'));
    await new Promise((done, fail) => {
        const read = indexed.transaction('s');
        const lookup = read.objectStore('s').index('small').get(17);
        read.oncomplete = () => lookup.result?.id === 17 ? done() : fail(new Error('small lookup'));
        read.onabort = () => fail(read.error || new Error('read aborted'));
        lookup.onerror = () => fail(lookup.error);
    });
    indexed.close();
    let kept = 'kept';
    try { (await open('fill', 3, (db, all) => { const store = all.objectStore('s'); for (let i = 0; i < indexes; i++) store.createIndex('i' + i, 'idx'); })).close(); }
    catch (error) { kept = error.name === 'Error' ? error.message : error.name; }
    document.title = `fills-index: small found, large ${kept}`;
})().catch(error => { document.title = `fills-index: ${error}`; });
</script>
PAGE
cat > one/fills-cache.html <<'PAGE'
<!DOCTYPE html><title>...</title><script>
const big = 'p'.repeat(1 << 20), most = 150;
(async () => {
    const cache = await caches.open('fill');
    if (location.search === '?vary') {
        const save = n => cache.put('http://localhost/' + n, new Response('ok', { headers: {
            Vary: Array.from({ length: n }, (_, i) => 'x-vary-' + i).join(',')
        } }));
        await save(256);
        const answer = await save(257).then(() => 'kept', e => e.name);
        const good = await (await cache.match('http://localhost/256')).text();
        const extra = await cache.match('http://localhost/257');
        document.title = `fills-cache: 256 ${good}, 257 ${answer}, ${extra ? 'present' : 'absent'}`;
        return;
    }
    const integrity = location.search === '?integrity';
    let kept = 0, title;
    try {
        for (let n = 0; n < most; n++) {
            const url = 'http://localhost/' + n;
            const key = integrity ? new Request(url, { integrity: big }) : new Request(url + big);
            await cache.put(key, new Response('x'));
            kept = n + 1;
        }
        title = `all ${most} kept`;
    }
    catch (error) { title = `${error.name} at ${kept}`; }
    document.title = `fills-cache: ${title}`;
})().catch(error => { document.title = `fills-cache: ${error}`; });
</script>
PAGE
run fills-index <<STEPS
open=file://$one/fills-index.html => fills-index: small found, large QuotaExceededError | /one/fills-index.html | /one/ | 1/1
STEPS
run fills-cache <<STEPS
open=file://$one/fills-cache.html => ~fills-cache: QuotaExceededError at (?:[45]\d|6[0-3]) \| /one/fills-cache\.html \| /one/ \| 1/1
STEPS
cp one/fills-cache.html .
run stores-vary <<STEPS
open=$web/fills-cache.html?vary => fills-cache: 256 ok, 257 QuotaExceededError, absent | web/fills-cache.html?vary | - | 1/1
js=document.title='...'; caches.open('drop').then(c => c.put('/key', new Response('drop'))).then(() => { document.title = 'saved'; }) => saved | web/fills-cache.html?vary | - | 1/1
network => saved | web/fills-cache.html?vary | - | 1/1
open=$web/w.html => w - - | web/w.html | - | 2/2
js=document.title='...'; (async () => { const names = await caches.keys(), gone = await caches.delete('drop'); document.title = names.includes('drop') && gone && !(await caches.has('drop')) ? 'listed and deleted' : 'other'; })() => listed and deleted | web/w.html | - | 2/2
js=document.title='...'; caches.open('fill').then(async c => { document.title = (await (await c.match('http://localhost/256')).text()) + ', ' + (await c.match('http://localhost/257') ? 'present' : 'absent'); }) => ok, absent | web/w.html | - | 2/2
STEPS
# Two websites and one disk. The second one's clock starts when the first one has asked for everything. The numbers in the addresses are for a disk that plant.py makes slow.
run reads-beside <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { window.buckets=await Promise.all(Array.from({length:32},async (_,i)=>{const c=await caches.open('group-'+i); for(let j=0;j<2;++j) await c.put('/part-'+j+'?slow=20',new Response(i+'-'+j)); return c;})); document.title='all ready'; })().catch(e=>{document.title=e.name;}) => all ready | web/w.html | - | 1/1
tab=$other/v.html => ~v - - \| $o/v\.html \| - \| 1/1$said
js=document.title='...'; caches.open('neighbor').then(async c=>{ window.neighbor=c; await c.put('/part',new Response('neighbor')); document.title='neighbor ready'; }).catch(e=>{document.title=e.name;}) => ~neighbor ready \| $o/v\.html \| - \| 1/1$said
window=0 => ~all ready \| web/w\.html \| - \| 1/1$said
js!=window.done=Promise.all(Array.from({length:2400},async (_,n)=>{ const i=n%32, replies=await buckets[i].matchAll(); if(replies.length!==2) throw Error(); for(let j=0;j<2;++j) if(await replies[j].text()!==i+'-'+j) throw Error(); return 1; })).then(a=>a.length+' reads complete',e=>e.name); fetch('/signal?reads') => wait
window!=1 => wait
js=document.title='...'; (async () => { if(await (await fetch('/wait-signal?reads')).text()!=='heard') throw Error(); const start=performance.now(), value=await (await neighbor.match('/part')).text(); document.title=value+(performance.now()-start<2000?' in time':' late'); })().catch(e=>{document.title=e.name;}) => ~neighbor in time \| $o/v\.html \| - \| 1/1$said
window=0 => ~all ready \| web/w\.html \| - \| 1/1$said
js=document.title='...'; done.then(value=>{document.title=value;}) => 2400 reads complete | web/w.html | - | 1/1
STEPS
# Forty frames in one page, each of another origin, have the line of that page's website together.
run reads-beside-frames <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; let ready=0, begun=0, over=0, end; window.finished=new Promise(done=>{ end=done; }); onmessage=e=>{ if(e.data==='ready') { if(++ready===40) document.title='forty ready'; } else if(e.data==='begun') { if(++begun===40) fetch('/signal?frames'); } else if(e.data!=='read') { document.title=e.data; end(e.data); } else if(++over===40) end('forty read'); }; for(let i=0;i<40;++i) { const f=document.createElement('iframe'); f.src='http://f'+i+'.localhost:$port/reader.html'; document.body.append(f); } => forty ready | web/w.html | - | 1/1
tab=$other/v.html => ~v - - \| $o/v\.html \| - \| 1/1$said
js=document.title='...'; caches.open('neighbor').then(async c=>{ window.neighbor=c; await c.put('/part',new Response('neighbor')); document.title='neighbor ready'; }).catch(e=>{document.title=e.name;}) => ~neighbor ready \| $o/v\.html \| - \| 1/1$said
window=0 => ~forty ready \| web/w\.html \| - \| 1/1$said
js!=for(const f of document.querySelectorAll('iframe')) f.contentWindow.postMessage('go','*') => wait
window!=1 => wait
js=document.title='...'; (async () => { if(await (await fetch('/wait-signal?frames')).text()!=='heard') throw Error(); const start=performance.now(), value=await (await neighbor.match('/part')).text(); document.title=value+(performance.now()-start<2000?' in time':' late'); })().catch(e=>{document.title=e.name;}) => ~neighbor in time \| $o/v\.html \| - \| 1/1$said
window=0 => ~forty ready \| web/w\.html \| - \| 1/1$said
js=document.title='...'; finished.then(value=>{document.title=value;}) => forty read | web/w.html | - | 1/1
STEPS
# The same for the first save after a new start of the network's process: it has all that this origin keeps measured, for each of the forty frames. The other website asks
# again and again from the first of these scans on, and its longest wait counts: each save looks for its entry on the disk before it asks for a scan, and nobody knows from
# outside when the other thirty-nine stand in the line.
run measures-beside <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; let ready=0, opened=0, begun=0, over=0, end; window.finished=new Promise(done=>{ end=done; }); onmessage=e=>{ if(e.data==='ready') { if(++ready===40) document.title='forty ready'; } else if(e.data==='opened') { if(++opened===40) document.title='forty opened'; } else if(e.data==='begun') { if(++begun===40) fetch('/signal?measures'); } else if(e.data!=='read') { document.title=e.data; end(e.data); } else if(++over===40) end('forty saved'); }; for(let i=0;i<40;++i) { const f=document.createElement('iframe'); f.src='http://f'+i+'.localhost:$port/reader.html'; document.body.append(f); } => forty ready | web/w.html | - | 1/1
tab=$other/v.html => ~v - - \| $o/v\.html \| - \| 1/1$said
js=document.title='...'; caches.open('neighbor').then(async c=>{ await c.put('/part',new Response('neighbor')); document.title='neighbor ready'; }).catch(e=>{document.title=e.name;}) => ~neighbor ready \| $o/v\.html \| - \| 1/1$said
network => ~neighbor ready \| $o/v\.html \| - \| 1/1$said
js=document.title='...'; caches.open('neighbor').then(c=>{ window.neighbor=c; document.title='neighbor again'; }).catch(e=>{document.title=e.name;}) => ~neighbor again \| $o/v\.html \| - \| 1/1$said
window=0 => ~forty ready \| web/w\.html \| - \| 1/1$said
js=document.title='...'; for(const f of document.querySelectorAll('iframe')) f.contentWindow.postMessage('open','*') => ~forty opened \| web/w\.html \| - \| 1/1$said
js!=for(const f of document.querySelectorAll('iframe')) f.contentWindow.postMessage('measure','*') => wait
window!=1 => wait
js=document.title='...'; (async () => { if(await (await fetch('/wait-signal?measures')).text()!=='heard') throw Error(); await new Promise(done=>setTimeout(done,1300)); let value, longest=0; for (const begun=performance.now(); longest<2000 && performance.now()-begun<4000;) { const start=performance.now(); value=await (await neighbor.match('/part')).text(); longest=Math.max(longest,performance.now()-start); await new Promise(done=>setTimeout(done,50)); } document.title=value+(longest<2000?' in time':' late'); })().catch(e=>{document.title=e.name;}) => ~neighbor in time \| $o/v\.html \| - \| 1/1$said
window=0 => ~forty opened \| web/w\.html \| - \| 1/1$said
js=document.title='...'; finished.then(value=>{document.title=value;}) => forty saved | web/w.html | - | 1/1
STEPS
# A website has its storage cleared while sixty of its reads wait, most of the time for another port of the same site that has the line: each of them is answered, and so are
# the other port's.
run clears-while-reading <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; caches.open('many').then(async c=>{ window.many=c; await c.put('/part?slow=50',new Response('many')); document.title='many ready'; }).catch(e=>{document.title=e.name;}) => many ready | web/w.html | - | 1/1
tab=http://localhost:$port2/v.html => ~v - - \| http://localhost:$port2/v\.html \| - \| 1/1$said
js=document.title='...'; caches.open('mine').then(async c=>{ window.mine=c; await c.put('/part?slow=600',new Response('mine')); document.title='mine ready'; }).catch(e=>{document.title=e.name;}) => ~mine ready \| http://localhost:$port2/v\.html \| - \| 1/1$said
js!=window.read=Promise.allSettled(Array.from({length:8},async ()=>(await mine.match('/part?slow=600')).text())).then(a=>a.filter(r=>r.value==='mine').length+' of mine') => wait
window!=0 => wait
js=document.title='...'; (async () => { const reads=Promise.allSettled(Array.from({length:60},()=>many.match('/part?slow=50'))); await new Promise(done=>setTimeout(done,300)); const start=performance.now(); await fetch('/forget-storage'); const cleared=performance.now()-start<3000 ? 'cleared in time' : 'cleared late'; document.title=(await reads).length+' answered, '+cleared+', '+(await caches.keys()).length+' left'; })().catch(e=>{document.title=e.name;}) => ~60 answered, cleared in time, 0 left \| web/w\.html \| - \| 1/1$said
window=1 => ~mine ready \| http://localhost:$port2/v\.html \| - \| 1/1$said
js=document.title='...'; read.then(value=>{ document.title=value; }) => ~8 of mine \| http://localhost:$port2/v\.html \| - \| 1/1$said
STEPS
# A page ends while its reads wait for the disk. Another tab of the same website does not wait for what nobody takes any more.
run reads-after-crash <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; caches.open('many').then(async c=>{ window.many=c; await c.put('/part?slow=150',new Response('many')); document.title='many ready'; }).catch(e=>{document.title=e.name;}) => many ready | web/w.html | - | 1/1
tab=$web/v.html => ~v - - \| web/v\.html \| - \| 1/1$said
js=document.title='...'; caches.open('mine').then(async c=>{ window.mine=c; await c.put('/part',new Response('mine')); document.title='mine ready'; }).catch(e=>{document.title=e.name;}) => ~mine ready \| web/v\.html \| - \| 1/1$said
window=0 => ~many ready \| web/w\.html \| - \| 1/1$said
js!=for(let i=0;i<60;++i) many.match('/part?slow=150').catch(()=>{}) => wait
later!=300 => wait
crash => ~.* \(the page's process ended\).*
window!=1 => wait
js=document.title='...'; (async () => { const start=performance.now(), value=await (await mine.match('/part')).text(); document.title=value+(performance.now()-start<2000?' in time':' late'); })().catch(e=>{document.title=e.name;}) => ~mine in time \| web/v\.html \| - \| 1/1$said
STEPS
# The tab shows one site, its user types the address of a second one, and that sends it on to a third: there it is a page that its user went to, and its scripts see what is
# its own. What may not come along from another site (NAME-strict) stays behind on that way, and comes along when the user types the third one's own address.
run typed-hop <<STEPS
open=$other/seen.html?first => ~seen nothing \| $o/seen\.html\?first \| - \| 1/1
open=http://f0.localhost:$port/w.html => ~w - - \| http://f0\.localhost:[0-9]+/w\.html \| - \| 2/2
open=$web/over/seen.html?second => ~seen first \| $o/seen\.html\?second \| - \| 3/3
js=document.title='own '+document.cookie.split('; ').map(c=>c.split('=')[0]).sort().join(' ') => ~own first first-strict second second-strict \| $o/seen\.html\?second \| - \| 3/3
open=http://f0.localhost:$port/v.html => ~v - - \| http://f0\.localhost:[0-9]+/v\.html \| - \| 4/4
open=$other/seen.html?third => ~seen first first-strict second second-strict \| $o/seen\.html\?third \| - \| 5/5
STEPS
# What was loaded ahead for a worker is what it answers with, in the tab of its process and in another one. Each page is asked for once.
run loads-ahead <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; navigator.serviceWorker.oncontrollerchange=()=>{ document.title='has a worker'; }; navigator.serviceWorker.register('/ahead.js').catch(e=>{document.title=e.name;}) => has a worker | web/w.html | - | 1/1
open=$web/ahead.html?one => ahead true, asked 1 | web/ahead.html?one | - | 2/2
tab=$web/ahead.html?two => ~ahead true, asked 1 \| web/ahead\.html\?two \| - \| 1/1$said
STEPS
# The same while the worker is busy: what was loaded ahead is there before the worker hears that somebody asks.
run loads-ahead-busy <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; navigator.serviceWorker.oncontrollerchange=()=>{ document.title='has a worker'; }; navigator.serviceWorker.register('/ahead.js').catch(e=>{document.title=e.name;}) => has a worker | web/w.html | - | 1/1
open=$web/ahead.html?three => ahead true, asked 1 | web/ahead.html?three | - | 2/2
js!=navigator.serviceWorker.controller.postMessage(3000) => wait
tab=$web/ahead.html?four => ~ahead true, asked 1 \| web/ahead\.html\?four \| - \| 1/1$said
STEPS
# The first tab's process has the worker. While the page there is busy, the worker answers the second tab from its cache.
run answers-while-busy <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; navigator.serviceWorker.oncontrollerchange=()=>{ document.title='has a worker'; }; navigator.serviceWorker.register('/cached.js').catch(e=>{document.title=e.name;}) => has a worker | web/w.html | - | 1/1
runs => has a worker | web/w.html | - | 1/1 (runs a worker)
tab=$web/v.html => ~v - - \| web/v\.html \| - \| 1/1$said
js=document.title='...'; fetch('/cached').then(r=>r.text()).then(t=>{ document.title=t+' at rest'; }).catch(e=>{document.title=e.name;}) => ~cached at rest \| web/v\.html \| - \| 1/1$said
runs => ~cached at rest \| web/v\.html \| - \| 1/1 \(runs no worker\)$said
window=0 => ~has a worker \| web/w\.html \| - \| 1/1$said
js!=fetch('/signal?busy').then(()=>{ const end=performance.now()+7000; while(performance.now()<end); }) => wait
window!=1 => wait
js=document.title='...'; (async () => { if(await (await fetch('/wait-signal?busy')).text()!=='heard') throw Error(); await new Promise(done=>setTimeout(done,500)); const start=performance.now(), value=await (await fetch('/cached')).text(); document.title=value+(performance.now()-start<2000?' in time':' late'); })().catch(e=>{document.title=e.name;}) => ~cached in time \| web/v\.html \| - \| 1/1$said
STEPS
# The readers on either side of the save each get one complete response, twelve times over: who writes into a file that is being read has to meet its reader.
run reads-during-save <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
threads => w - - | web/w.html | - | 1/1 (network threads marked)
js=document.title='...'; (async () => { const c=await caches.open('versions'), old='a'.repeat(3*1024*1024), next='b'.repeat(8192), read=async () => (await c.match('/version')).text(), readers=() => Array.from({length:6},read); let whole=0, seen=0; for (let round=0;round<12;++round) { await c.put('/version',new Response(old)); const early=readers(), save=c.put('/version',new Response(next)), late=readers(); const [values]=await Promise.all([Promise.all([...early,...late]),save]); if (!values.every(x=>x===old || x===next) || await read()!==next) throw Error(); whole+=values.length; seen+=values.includes(old); } document.title=whole+' complete, '+(seen ? 'old seen' : 'none old')+', new saved'; })().catch(e=>{document.title=e.name;}) => 144 complete, old seen, new saved | web/w.html | - | 1/1
threads => 144 complete, old seen, new saved | web/w.html | - | 1/1 (network threads bounded)
STEPS
run saves-inline <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const c=await caches.open('small'); await c.put('/small',new Response('X'.repeat(5*1024*1024))); await c.put('/small',new Response('word')); document.title=await (await c.match('/small')).text(); })().catch(e=>{document.title=e.name;}) => word | web/w.html | - | 1/1
STEPS
# Second start in the same profile. The short response is absent, and the list, which reads no bodies, still names it. A put at the same address restores it.
run repairs-cache <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const c=await caches.open('repair'); if (await c.match('/body')) throw Error(); const listed=(await c.keys()).length, replacement='R'.repeat(100000); await c.put('/body',new Response(replacement)); document.title='miss, '+listed+' listed, then '+(await (await c.match('/body')).text() === replacement ? 'restored' : 'wrong'); })().catch(e => { document.title=e.name; }) => miss, 1 listed, then restored | web/w.html | - | 1/1
STEPS
# Second start again, and the body has lost its record. Whoever opens the cache finds nothing, and the body goes.
run forgets-body <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const c=await caches.open('repair'); document.title=(await c.match('/body') ? 'there' : 'absent')+', '+(await c.keys()).length+' listed'; })().catch(e => { document.title=e.name; }) => absent, 0 listed | web/w.html | - | 1/1
STEPS
# Second start again, and the list of the caches is damaged, or may not be read. Nothing opens, and nothing is deleted for it.
run keeps-damaged <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; caches.open('repair').then(()=>{ document.title='opened'; },e=>{ document.title='refused, '+e.name; }) => refused, TypeError | web/w.html | - | 1/1
STEPS
run keeps-shut <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; caches.open('repair').then(()=>{ document.title='opened'; },e=>{ document.title='refused, '+e.name; }) => refused, TypeError | web/w.html | - | 1/1
STEPS
# The record of /body goes while the browser runs (meddle). The next save at the same address restores it.
run repairs-header <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const say=x=>fetch('/signal?repairs-header-'+x), hear=async x=>{ if(await (await fetch('/wait-signal?repairs-header-'+x)).text()!=='heard') throw Error(); }; const c=await caches.open('repair'), late='R'.repeat(100000); await c.put('/body',new Response('Q'.repeat(100000))); await say('saved'); await hear('ready'); await c.put('/body',new Response(late)); document.title=await (await c.match('/body')).text() === late ? 'restored' : 'wrong'; })().catch(e=>{document.title=e.name;}) => restored | web/w.html | - | 1/1
STEPS
# For a while nothing can be written beside the body, nor taken away there (meddle). The page hears that its save failed, and has what it had, also when the cache is opened
# anew. The next save is in its place.
run fails-write <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const say=x=>fetch('/signal?fails-write-'+x), hear=async x=>{ if(await (await fetch('/wait-signal?fails-write-'+x)).text()!=='heard') throw Error(); }; const c=await caches.open('refused'), save=x=>c.put(new Request('/body',{headers:{'X-Mark':x}}),new Response(x.repeat(100000),x==='R' ? {headers:{Vary:'X-Mark'}} : {})), is=async () => { const r=await c.match('/body'), all=await c.keys(); return (r ? ({Q:'old',R:'new'})[(await r.text())[0]] : 'absent')+' of '+(all.length ? all[0].headers.get('X-Mark') : 'nothing'); }; await save('Q'); await say('saved'); await hear('shut'); const answer=await save('R').then(()=>'saved',e=>e.name), left=await is(); await say('tried'); await hear('ready'); document.title=answer+', '+left+', still '+await is(); })().catch(e=>{document.title=e.name;}) => TypeError, old of Q, still old of Q | web/w.html | - | 1/1
reload => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { window.c=await caches.open('refused'); window.is=async () => { const r=await c.match('/body'); return r ? ({Q:'old',R:'new'})[(await r.text())[0]] : 'absent'; }; const was=await is(); await c.put('/body',new Response('R'.repeat(100000))); document.title=was+', then '+await is(); })().catch(e=>{document.title=e.name;}) => old, then new | web/w.html | - | 1/1
reload => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const c=await caches.open('refused'), r=await c.match('/body'); document.title=(await c.keys()).length+' listed, '+(r ? ({Q:'old',R:'new'})[(await r.text())[0]] : 'absent'); })().catch(e=>{document.title=e.name;}) => 1 listed, new | web/w.html | - | 1/1
STEPS
# The same with a longer body in the save that fails, and nothing after it: the count is that of the old one again.
run counts-failed <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const say=x=>fetch('/signal?counts-failed-'+x), hear=async x=>{ if(await (await fetch('/wait-signal?counts-failed-'+x)).text()!=='heard') throw Error(); }; const c=await caches.open('refused'), save=(x,n)=>c.put('/body',new Response(x.repeat(n))); await save('Q',100000); await say('saved'); await hear('shut'); const answer=await save('R',300000).then(()=>'saved',e=>e.name); await say('tried'); await hear('ready'); document.title=answer+', '+(await (await c.match('/body')).text()).length+' left'; })().catch(e=>{document.title=e.name;}) => TypeError, 100000 left | web/w.html | - | 1/1
STEPS
# The network's process may write no file longer than two million bytes for a while: a save of four million breaks off in the middle. Nothing of it stays on the disk or in
# the count, and the next one has its place.
run breaks-off <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const big=await caches.open('big'); window.big=big; window.save=(key,x,n)=>big.put(key,new Response(x.repeat(n))); await save('/body','Q',1000000); document.title='first saved'; })().catch(e=>{document.title=e.name;}) => first saved | web/w.html | - | 1/1
writes=2000000 => first saved | web/w.html | - | 1/1 (writes are limited)
js=document.title='...'; (async () => { const answer=await save('/body','R',4000000).then(()=>'saved',e=>e.name), left=await big.match('/body') ? 'there' : 'absent'; await save('/other','S',100000); document.title=answer+', '+left+', '+(await big.keys()).length+' listed, '+(await (await big.match('/other')).text())[0]; })().catch(e=>{document.title=e.name;}) => TypeError, absent, 1 listed, S | web/w.html | - | 1/1
STEPS
# The disk index keeps the address and a key without the query. A deletion makes room immediately.
run fills-disk-index <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const c=await caches.open('long'), path='x'.repeat(1024*1024), key=i => '/' + i + '/' + path + '?q', save=i => c.put(key(i), new Response('body-' + i)); let n=0, answer='full'; try { for (; n<36; ++n) await save(n); } catch (e) { answer=e.name; } if (await c.match(key(n)) || !(await c.delete(key(0)))) throw Error(); await save(n); document.title=answer + ' at ' + n + ', then ' + await (await c.match(key(n))).text(); })().catch(e => { document.title=e.name; }) => ~QuotaExceededError at (3[01]), then body-\1 \| web/w\.html \| - \| 1/1
STEPS
# A name is removed while the page holds its cache, and the network's process ends. The next one lets go of what no list names, and of nothing else.
run forgets-removed <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const save=async (name,x)=>{ const c=await caches.open(name); await c.put('/body',new Response(x.repeat(100000))); return c; }; await save('kept','K'); window.held=await save('held','H'); if(!await caches.delete('held')) throw Error(); document.title='holds '+(await (await held.match('/body')).text())[0]; })().catch(e=>{document.title=e.name;}) => holds H | web/w.html | - | 1/1
network => holds H | web/w.html | - | 1/1
js=document.title='...'; (async () => { await (await caches.open('next')).put('/body',new Response('N'.repeat(100000))); const read=async name=>(await (await (await caches.open(name)).match('/body')).text())[0]; document.title=(await caches.keys()).join(' ')+', '+await read('kept')+await read('next'); })().catch(e=>{document.title=e.name;}) => kept next, KN | web/w.html | - | 1/1
STEPS
# The network's next process begins two and a half seconds late. The page waits for it in the middle of its script, and goes on then.
run begins-late <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { await (await caches.open('kept')).put('/word',new Response('found again')); document.title='saved'; })().catch(e=>{document.title=e.name;}) => saved | web/w.html | - | 1/1
slow-start=2500 => saved | web/w.html | - | 1/1
network => saved | web/w.html | - | 1/1
js=document.title='...'; (async () => { document.title=await (await (await caches.open('kept')).match('/word')).text(); })().catch(e=>{document.title=e.name;}) => found again | web/w.html | - | 1/1
STEPS
# The only name goes while the page holds its cache, and then the site's storage is cleared: the cache and its files go with it.
run clears-removed <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { window.only=await caches.open('only'); await only.put('/body',new Response('Q'.repeat(100000))); if(!await caches.delete('only')) throw Error(); document.title='holds '+(await (await only.match('/body')).text())[0]; })().catch(e=>{document.title=e.name;}) => holds Q | web/w.html | - | 1/1
js=document.title='...'; (async () => { await fetch('/forget-storage'); const left=await only.match('/body').then(r=>r ? 'there' : 'absent',()=>'absent'); document.title=left+', '+(await caches.keys()).length+' names'; })().catch(e=>{document.title=e.name;}) => absent, 0 names | web/w.html | - | 1/1
STEPS
# The list of the names cannot be written: the new name is refused, and the next network's process still finds the old ones.
run keeps-list <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { for(const name of ['one','two']) await (await caches.open(name)).put('/word',new Response(name)); document.title='two saved'; })().catch(e=>{document.title=e.name;}) => two saved | web/w.html | - | 1/1
writes=30 => two saved | web/w.html | - | 1/1 (writes are limited)
js=document.title='...'; (async () => { const answer=await caches.open('three').then(()=>'opened',e=>e.name); document.title=answer+', '+(await caches.keys()).join(' '); })().catch(e=>{document.title=e.name;}) => TypeError, one two | web/w.html | - | 1/1
network => TypeError, one two | web/w.html | - | 1/1
js=document.title='...'; (async () => { const read=async name=>(await (await (await caches.open(name)).match('/word')).text()); document.title=(await caches.keys()).join(' ')+', '+await read('one')+' '+await read('two'); })().catch(e=>{document.title=e.name;}) => one two, one two | web/w.html | - | 1/1
STEPS
# Nothing fits on the disk any more, not even a shorter list of the names. A page of the next browser removes the large cache: what lay in it makes the room. The names are long,
# so that no small thing that goes elsewhere makes enough.
run removes-when-full <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { for(const [name,size] of [['large',20<<20],['small',5]]) await (await caches.open(name+' '+'n'.repeat(300000))).put('/word',new Response(new Uint8Array(size))); document.title='two saved'; })().catch(e=>{document.title=e.name;}) => two saved | web/w.html | - | 1/1
anew => w - - | web/w.html | - | 1/1
fill= => w - - | web/w.html | - | 1/1 (the disk is full)
js=document.title='...'; (async () => { const short=async ()=>(await caches.keys()).map(n=>n.split(' ')[0]).join(' '); const answer=await caches.delete('large '+'n'.repeat(300000)).catch(e=>e.name); document.title=answer+', '+await short(); })().catch(e=>{document.title=e.name;}) => true, small | web/w.html | - | 1/1
network => true, small | web/w.html | - | 1/1
js=document.title='...'; (async () => { const names=await caches.keys(), c=await caches.open(names[0]); document.title=names.map(n=>n.split(' ')[0]).join(' ')+' of '+(await (await c.match('/word')).arrayBuffer()).byteLength; })().catch(e=>{document.title=e.name;}) => small of 5 | web/w.html | - | 1/1
STEPS
# The same with four caches that all go at once, as a worker tidies up after an update.
run removes-together <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const names=['a','b','c','d'].map(n=>n+'?slow=300 '+'n'.repeat(300000)); for(const name of names) await (await caches.open(name)).put('/word',new Response(new Uint8Array(6<<20))); document.title='four saved'; })().catch(e=>{document.title=e.name;}) => four saved | web/w.html | - | 1/1
anew => w - - | web/w.html | - | 1/1
fill= => w - - | web/w.html | - | 1/1 (the disk is full)
js=document.title='...'; (async () => { const names=['a','b','c','d'].map(n=>n+'?slow=300 '+'n'.repeat(300000)), answers=await Promise.all(names.map(n=>caches.delete(n).catch(e=>e.name))); document.title=answers.join(' ')+', '+(await caches.keys()).length+' left'; })().catch(e=>{document.title=e.name;}) => true true true true, 0 left | web/w.html | - | 1/1
STEPS
# A page still holds the cache: it is refused, and the page has what it had. With room again the name goes, and the page can still read.
run removes-while-held <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { window.name1='large '+'n'.repeat(300000); window.held=await caches.open(name1); window.has=async ()=>{ const r=await held.match('/word'); return r ? (await r.arrayBuffer()).byteLength>>20 : 'nothing'; }; await held.put('/word',new Response(new Uint8Array(20<<20))); document.title='has '+await has(); })().catch(e=>{document.title=e.name;}) => has 20 | web/w.html | - | 1/1
fill= => has 20 | web/w.html | - | 1/1 (the disk is full)
js=document.title='...'; (async () => { const answer=await caches.delete(name1).catch(e=>e.name); document.title=answer+', '+(await caches.keys()).length+' left, has '+await has(); })().catch(e=>{document.title=e.name;}) => TypeError, 1 left, has 20 | web/w.html | - | 1/1
fill=off => TypeError, 1 left, has 20 | web/w.html | - | 1/1 (the disk has room)
js=document.title='...'; (async () => { const answer=await caches.delete(name1).catch(e=>e.name); document.title=answer+', '+(await caches.keys()).length+' left, has '+await has(); })().catch(e=>{document.title=e.name;}) => true, 0 left, has 20 | web/w.html | - | 1/1
STEPS
# The list cannot be written, and not for want of room (meddle). Nothing goes, neither the name nor what lies in the cache.
run removes-on-error <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { for(const name of ['one','two']) await (await caches.open(name)).put('/word',new Response(name.repeat(40000))); document.title='two saved'; })().catch(e=>{document.title=e.name;}) => two saved | web/w.html | - | 1/1
anew => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const say=x=>fetch('/signal?removes-on-error-'+x), hear=async x=>{ if(await (await fetch('/wait-signal?removes-on-error-'+x)).text()!=='heard') throw Error(); }; await say('saved'); await hear('shut'); const answer=await caches.delete('one').catch(e=>e.name); await say('tried'); await hear('ready'); const read=async n=>{ const r=await (await caches.open(n)).match('/word'); return r ? (await r.text()).slice(0,3) : 'nothing'; }; document.title=answer+', '+(await caches.keys()).join(' ')+', '+await read('one')+' '+await read('two'); })().catch(e=>{document.title=e.name;}) => TypeError, one two, one two | web/w.html | - | 1/1
STEPS
# A page asks for a removal while another list is being written, and its process ends: what has arrived is done.
run removes-on-leaving <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; caches.open('old').then(()=>{document.title='old there';},e=>{document.title=e.name;}) => old there | web/w.html | - | 1/1
js=document.title='...'; caches.open('slowly?slow=2500'); caches.delete('old'); setTimeout(()=>{document.title='sent';},800) => sent | web/w.html | - | 1/1
crash => ~.* \(the page's process ended\)
open=$web/v.html => v - - | web/v.html | - | 2/2
js=document.title='...'; (async () => { document.title=(await caches.keys()).map(n=>n.split('?')[0]).join(' '); })().catch(e=>{document.title=e.name;}) => slowly | web/v.html | - | 2/2
STEPS
# One tab opens a new name and its list takes long to write (?slow= in a name, in an engine that plant.py has been over). As soon as another tab is shown the name, the network's
# process ends: the name is there in the next one.
run names-on-the-way <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; caches.open('first').then(()=>{document.title='first there';},e=>{document.title=e.name;}) => first there | web/w.html | - | 1/1
tab=$web/v.html => ~v - - \| web/v\.html \| - \| 1/1$said
window!=0 => wait
js!=caches.open('second?slow=1500'); fetch('/signal?names-on-the-way') => wait
window!=1 => wait
js=document.title='...'; (async () => { if(await (await fetch('/wait-signal?names-on-the-way')).text()!=='heard') throw Error(); await new Promise(done=>setTimeout(done,300)); for(let i=0;i<400;++i) { if((await caches.keys()).length===2) { document.title='shown'; return; } await new Promise(done=>setTimeout(done,10)); } document.title='never shown'; })().catch(e=>{document.title=e.name;}) => ~shown \| web/v\.html \| - \| 1/1$said
network => ~shown \| web/v\.html \| - \| 1/1$said
js=document.title='...'; (async () => { document.title=(await caches.keys()).map(n=>n.split('?')[0]).join(' '); })().catch(e=>{document.title=e.name;}) => ~first second \| web/v\.html \| - \| 1/1$said
STEPS
# While a list takes long to write, another website hears the names of its own caches. That question goes to the storage every time; a value of localStorage does not.
run names-beside <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
tab=$other/v.html => ~v - - \| $o/v\.html \| - \| 1/1$said
window!=0 => wait
js!=window.done=caches.open('slowly?slow=4000').then(()=>'opened',e=>e.name); fetch('/signal?names-beside') => wait
window!=1 => wait
js=document.title='...'; (async () => { if(await (await fetch('/wait-signal?names-beside')).text()!=='heard') throw Error(); await new Promise(done=>setTimeout(done,300)); const start=performance.now(), names=await caches.keys(); document.title=names.length+' names'+(performance.now()-start<2000 ? ' in time' : ' late'); })().catch(e=>{document.title=e.name;}) => ~0 names in time \| $o/v\.html \| - \| 1/1$said
window=0 => ~w - - \| web/w\.html \| - \| 1/1$said
js=document.title='...'; done.then(value=>{document.title=value;}) => opened | web/w.html | - | 1/1
STEPS
# A website's first name is on its way to the disk when its storage is cleared: it does not come after all. The next name does, and is not taken for written too early.
run clears-while-writing <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const early=caches.open('early?slow=1500').then(()=>'in time',()=>'refused'); await new Promise(done=>setTimeout(done,300)); await fetch('/forget-storage'); const next=caches.open('next?slow=1500'); const answer=await early; await next; document.title=(answer==='refused' || answer==='in time' ? 'cleared, ' : 'odd, ')+(await caches.keys()).map(n=>n.split('?')[0]).join(' '); })().catch(e=>{document.title=e.name;}) => cleared, next | web/w.html | - | 1/1
network => cleared, next | web/w.html | - | 1/1
js=document.title='...'; (async () => { document.title='still '+(await caches.keys()).map(n=>n.split('?')[0]).join(' '); })().catch(e=>{document.title=e.name;}) => still next | web/w.html | - | 1/1
STEPS
# Removing a name and opening it again in the same turn preserves the old handle.
run reuses-cache-name <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const old=await caches.open('replace'); await old.put('/key',new Response('old')); const [gone,fresh]=await Promise.all([caches.delete('replace'),caches.open('replace')]); if (!gone || await fresh.match('/key')) throw Error(); await fresh.put('/key',new Response('new')); document.title=await (await old.match('/key')).text() + ' then ' + await (await fresh.match('/key')).text(); })().catch(e => { document.title=e.name; }) => old then new | web/w.html | - | 1/1
STEPS
# One tab opens a new name and is too busy to hear the answer; the other one removes the name in between and uses it anew. What was opened first can still be used.
run deletes-while-opening <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
tab=$web/v.html => ~v - - \| web/v\.html \| - \| 1/1$said
js!=document.title='...'; const {port1,port2}=new MessageChannel(), over=new Promise(done=>{ let left=4; port1.onmessage=()=>{ const end=performance.now()+1500; while(performance.now()<end); if(--left) port2.postMessage(0); else done(); }; }); caches.open('fresh').then(async c=>{window.fromOpen=c; await over; document.title='opened';},e=>{document.title=e.name;}); port2.postMessage(0) => wait
window!=0 => wait
js=document.title='...'; (async () => { for (let i=0;i<1200;++i) { if (await caches.delete('fresh')) { const c=await caches.open('fresh'); if (await c.match('/key')) throw Error(); await c.put('/key',new Response('new')); document.title='deleted, then new'; return; } await new Promise(done=>setTimeout(done,5)); } document.title='never there'; })().catch(e=>{document.title=e.name;}) => ~deleted, then new \| web/w\.html \| - \| 1/1$said
window=1 => ~opened \| web/v\.html \| - \| 1/1$said
js=document.title='...'; (async () => { await fromOpen.put('/check',new Response('usable')); const c=await caches.open('fresh'); document.title=await (await fromOpen.match('/check')).text()+(await c.match('/check') ? ' in both' : '')+', beside '+await (await c.match('/key')).text(); })().catch(e=>{document.title=e.name;}) => ~usable, beside new \| web/v\.html \| - \| 1/1$said
STEPS
# Each result matters when a page saves a group of files at once.
run saves-forty <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const c=await caches.open('files'), keys=Array.from({ length: 40 }, (_,i) => '/file-' + i); await Promise.all(keys.map(k => c.put(k, new Response(k)))); const values=await Promise.all(keys.map(async k => (await c.match(k)).text())); document.title = values.filter((v,i) => v === keys[i]).length + ' read back'; })().catch(e => { document.title=e.name; }) => 40 read back | web/w.html | - | 1/1
STEPS
# Navigate in the same step as the saves, which are large enough to take longer. The next document checks all eight distinct bodies.
run saves-before-leaving <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; caches.open('leaving').then(c => { for (let i=0; i<8; ++i) c.put('/part-' + i, new Response('body-' + i + 'x'.repeat(4000000))); location.href='/v.html'; }) => v - - | web/v.html | - | 2/2
js=document.title='...'; (async () => { const c=await caches.open('leaving'); for (let n=0; n<100 && (await c.keys()).length<8; ++n) await new Promise(done => setTimeout(done, 50)); for (let i=0; i<8; ++i) if (await (await c.match('/part-' + i)).text() !== 'body-' + i + 'x'.repeat(4000000)) throw Error(); document.title='eight read back'; })().catch(e => { document.title=e.name; }) => eight read back | web/v.html | - | 2/2
STEPS
# One address is there, and two answers that differ by a header are saved over it together. Each has an entry of its own.
run saves-varying <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const c=await caches.open('varying'), ask=kind => new Request('/varies', { headers: { 'X-Kind': kind } }); await c.put('/varies', new Response('plain')); await c.addAll([ask('a'), ask('b')]); document.title=(await c.keys()).length+' listed'; })().catch(e => { document.title=e.name; }) => 2 listed | web/w.html | - | 1/1
STEPS
# A save over an entry puts all of its own request there: its headers, by which the new answer varies, and what else the page has said of it.
look="window.look=async c => { const ask=kind => new Request('/varies', { headers: { 'X-Kind': kind }, credentials: 'omit', referrer: '' }), found=async q => { const r=await c.match(q); return r ? await r.text() : 'nothing'; }, all=await c.keys(), q=all[0]; document.title=all.length+' of '+q.headers.get('X-Kind')+' '+q.credentials+' '+(q.referrer || 'unnamed')+': a '+await found(ask('a'))+', b '+await found(ask('b'))+', plain '+await found('/varies'); }"
over="await c.put('/varies', new Response('first')); await c.put(new Request('/varies', { headers: { 'X-Kind': 'a' }, credentials: 'omit', referrer: '' }), new Response('second', { headers: { Vary: 'X-Kind' } }))"
run saves-request <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; $look; (async () => { const c=await caches.open('request'); $over; await look(c); })().catch(e => { document.title=e.name; }) => 1 of a omit unnamed: a second, b nothing, plain nothing | web/w.html | - | 1/1
STEPS
# And so it lies on the disk, for a network's process that was not there.
run keeps-request <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const c=await caches.open('request'); $over; document.title='saved'; })().catch(e => { document.title=e.name; }) => saved | web/w.html | - | 1/1
network => saved | web/w.html | - | 1/1
reload => w - - | web/w.html | - | 1/1
js=document.title='...'; $look; caches.open('request').then(look).catch(e => { document.title=e.name; }) => 1 of a omit unnamed: a second, b nothing, plain nothing | web/w.html | - | 1/1
STEPS
# Overlapping saves to one existing address all complete. The last response is one of the eight.
run saves-together <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=document.title='...'; (async () => { const c = await caches.open('same'), save = s => c.put('/key', new Response(s)), values = Array.from({ length: 8 }, (_, i) => 'x'.repeat(i + 1)); await save('before'); await Promise.all(values.map(save)); document.title = values.includes(await (await c.match('/key')).text()) ? 'eight saved' : 'other'; })().catch(e => { document.title = e.name; }) => eight saved | web/w.html | - | 1/1
js=document.title='...'; (async () => { const c = await caches.open('same'); const values = Array.from({ length: 8 }, (_, i) => 'y'.repeat(i + 1)), tasks = []; for (const v of values) { if (tasks.length === 4) tasks.push(c.delete('/key')); tasks.push(c.put('/key', new Response(v))); } await Promise.all(tasks); document.title = 'saved with delete'; })().catch(e => { document.title = e.name; }) => saved with delete | web/w.html | - | 1/1
STEPS
run fills-vary <<STEPS
open=file://$one/fills-cache.html?vary => fills-cache: 256 ok, 257 QuotaExceededError, absent | /one/fills-cache.html?vary | /one/ | 1/1
STEPS
run fills-integrity <<STEPS
open=file://$one/fills-cache.html?integrity => ~fills-cache: QuotaExceededError at (?:[45]\d|6[0-3]) \| /one/fills-cache\.html\?integrity \| /one/ \| 1/1
STEPS
# The limit is for new names. A saved name still opens at the limit, and removing one makes room.
run many-caches <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
threads => w - - | web/w.html | - | 1/1 (network threads marked)
js=window.more = async () => { document.title='...'; const n = (await caches.keys()).length; await Promise.all(Array.from({ length: 128 }, (_, i) => caches.open('cache-' + (n + i)))); document.title = (await caches.keys()).length + ' caches'; }; more() => 128 caches | web/w.html | - | 1/1
js=more() => 256 caches | web/w.html | - | 1/1
js=more() => 384 caches | web/w.html | - | 1/1
js=more() => 512 caches | web/w.html | - | 1/1
js=more() => 640 caches | web/w.html | - | 1/1
js=more() => 768 caches | web/w.html | - | 1/1
js=more() => 896 caches | web/w.html | - | 1/1
js=more() => 1024 caches | web/w.html | - | 1/1
threads => 1024 caches | web/w.html | - | 1/1 (network threads bounded)
js=document.title='...'; (async () => { const add=()=>caches.open('extra').then(() => 'opened', e => e.name); const full=await add(); window.held=await caches.open('cache-0'); if (await caches.has('extra') || !await caches.delete('cache-0')) throw Error(); document.title = full + ', held ' + await add(); })().catch(e => { document.title=e.name; }) => QuotaExceededError, held QuotaExceededError | web/w.html | - | 1/1
reload => w - - | web/w.html | - | 1/1
js=document.title='...'; caches.open('extra').then(async () => { document.title = (await caches.keys()).length + ' after replacement'; }).catch(e => { document.title=e.name; }) => 1024 after replacement | web/w.html | - | 1/1
STEPS
# Two bodies leave just under 8 MiB for names. Each long name needs 2 MiB even with no records.
# Keep the list short as the engine sends it back to the page whenever it changes.
cat > one/fills-names.html <<'PAGE'
<!DOCTYPE html><title>...</title><script>
(async () => {
    const cache = await caches.open('bodies');
    for (const path of ['one', 'two'])
        await cache.put('http://localhost/' + path, new Response(new Uint8Array(28 << 20)));

    const suffix = '\u0100'.repeat(1 << 20);
    for (const prefix of ['a', 'b', 'c'])
        await caches.open(prefix + suffix);
    const next = 'd' + suffix;
    const answer = await caches.open(next).then(() => 'opened', error => error.name);
    await caches.open('a' + suffix);
    await caches.open('short');
    document.title = `fills-names: three opened, fourth ${answer}, ${await caches.has(next) ? 'present' : 'absent'}, reopened and short OK`;
})().catch(error => { document.title = `fills-names: ${error}`; });
</script>
PAGE
run fills-names <<STEPS
open=file://$one/fills-names.html => fills-names: three opened, fourth QuotaExceededError, absent, reopened and short OK | /one/fills-names.html | /one/ | 1/1
STEPS
# What is put in the place of something else is paid for in full: for a while both are there.
cat > one/fills-again.html <<'PAGE'
<!DOCTYPE html><title>...</title><script>
(async () => {
    const cache = await caches.open('fill'), address = 'http://localhost/again';
    const put = size => cache.put(address, new Response(new Uint8Array(size << 20))).then(() => 'kept', error => error.name);
    const small = [await put(20), await put(20)]; await cache.delete(address);
    const large = [await put(40), await put(40)];
    document.title = `fills-again: 20 MB ${small.join(', then ')}; 40 MB ${large.join(', then ')}`;
})().catch(error => { document.title = `fills-again: ${error}`; });
</script>
PAGE
run fills-again <<STEPS
open=file://$one/fills-again.html => fills-again: 20 MB kept, then kept; 40 MB kept, then QuotaExceededError | /one/fills-again.html | /one/ | 1/1
STEPS
# room.html?N: whether there is room for N MB in a database, or for how many. In a frame it tells the page around it.
cat > room.html <<'PAGE'
<!DOCTYPE html><title>...</title><script>
(async () => {
    const most = Number(location.search.slice(1)), open = indexedDB.open('room', 1);
    const base = await new Promise((done, fail) => { open.onupgradeneeded = () => open.result.createObjectStore('room'); open.onsuccess = () => done(open.result); open.onerror = () => fail(open.error); });
    const put = key => new Promise((done, fail) => { const all = base.transaction('room', 'readwrite'); all.objectStore('room').put(new Uint8Array(1 << 20), key); all.oncomplete = done; all.onabort = () => fail(all.error); });
    let n = 0;
    try { for (; n < most; n++) await put(n); return `for all ${most}`; } catch (error) { return `for ${n}, then ${error.name}`; }
})().catch(error => error).then(is => { document.title = `room: ${is}`; if (parent !== window) parent.postMessage(document.title, '*'); });
</script>
PAGE
# All ports of a website have one end together, and another website has its own.
run fills-ports <<STEPS
open=$web/room.html?40 => room: for all 40 | web/room.html?40 | - | 1/1
open=http://localhost:$port2/room.html?40 => ~room: for [12]\d, then QuotaExceededError \| http://localhost:$port2/room\.html\?40 \| - \| 2/2
open=$other/room.html?40 => ~room: for all 40 \| $o/room\.html\?40 \| - \| 3/3
STEPS
# Where the browser keeps things on the disk, the database of another website's frame lies in memory all the same, and has the end of what lies there. The same
# website as a page of its own has the room of the disk.
room=${frame/"$web/stores.html"/"$other/room.html?75"}
run fills-frame <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=$room => ~room: for [56]\d, then QuotaExceededError \| web/w\.html \| - \| 1/1
open=$other/room.html?75 => ~room: for all 75 \| $o/room\.html\?75 \| - \| 2/2
STEPS
# Workers of a website. One that is asked for in the name of another process is refused, and none runs in a local page's process.
run works --taken <<STEPS
open=$L?leads#then=works&$its => works: its own registered, for another refused | web/taken.html?works# | - | 2/2
STEPS
run works-quietly --taken <<STEPS
open=$L?leads#then=works&quiet=1&$its => works: sent | web/taken.html?works# | - | 2/2
workers= => works: sent | web/taken.html?works# | - | 2/2 (none runs in a local page's process)
back => leads: here | /one/taken.html?leads# | /one/ | 1/2
STEPS
# Nobody hands in the script of another website's worker, speaks to that worker, or has it forgotten.
there="navigator.serviceWorker.getRegistration('/scope/').then(async is => { document.title = (is?.active ? 'a worker' : 'no worker') + ', heard ' + (await (await caches.match('/heard'))?.text() ?? 'nothing'); })"
run finishes --taken <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
windows!= => 
js=window.other = window.open('$web/v.html') => w - - | web/w.html | - | 1/1
js=navigator.serviceWorker.register('/slow/own.js', { scope: '/scope/' }) => w - - | web/w.html | - | 1/1
window=1 => v - - | web/v.html | - | 1/1
open=$other/taken.html?finishes#$its => ~finishes: sent \| $o/taken\.html\?finishes# \| - \| 2/2
window=0 => w - - | web/w.html | - | 1/1
js=$there => no worker, heard nothing | web/w.html | - | 1/1
STEPS
for w in meddles speaks; do run "$w" --taken <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=navigator.serviceWorker.register('/own.js', { scope: '/scope/' }) => w - - | web/w.html | - | 1/1
js=$there => a worker, heard nothing | web/w.html | - | 1/1
open=$other/taken.html?meddles#$([ $w = meddles ] || echo 'speaks=1&')$its => ~meddles: sent \| $o/taken\.html\?meddles# \| - \| 2/2
open=$web/w.html => w - - | web/w.html | - | 3/3
js=$there => a worker, heard nothing | web/w.html | - | 3/3
STEPS
done
# A process makes itself a client of another website's worker: it forges a main-frame navigation that names that site, so the
# network's process tells it that site's registration and controls its client by it. Its own first party lets the load through.
run controls --taken <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
js=navigator.serviceWorker.register('/own.js', { scope: '/' }) => w - - | web/w.html | - | 1/1
open=$other/taken.html?controls#$its => ~controls: nobody.*
STEPS
# A worker's route to the caches leads to those of its own website, whoever the load says that asks. The other website's page is there all the time, so its cache is too.
run routes --taken <<STEPS
open=$web/w.html => w - - | web/w.html | - | 1/1
windows!= => 
js=window.other = window.open('$web/v.html') => w - - | web/w.html | - | 1/1
js=caches.open('kept').then(cache => cache.put('/theirs', new Response('kept there', { headers: { 'X-Kept': 'kept there' } }))).then(() => { document.title = 'keeps'; }) => keeps | web/w.html | - | 1/1
window=1 => v - - | web/v.html | - | 1/1
open=$other/taken.html?routes#$its => ~routes: its own from the cache, another's from the server \| $o/taken\.html\?routes# \| - \| 2/2
STEPS
run fails --taken <<STEPS
open=$L?leads#then=fails&$its => ~fails: sent \| web/taken\.html\?fails# \| - \| 2/2.*
back => ~leads: here \| /one/taken\.html\?leads# \| /one/ \| 1/2.*
STEPS
run says-blob --taken <<STEPS
open=$web/taken.html?says#by=part&blobbed=1&$its => says: sent | web/taken.html?came# | - | 1/1
STEPS
# A website says that its page is another website's. The browser does not name that one, and it does not go on naming the page that was there.
for w in part open; do run "says-$w-site" --taken <<STEPS
open=$web/taken.html?says#by=$w&site=1&$its => says: sent | about:blank | - | 1/1
STEPS
done
# The same on its way to a page of its own, which comes then: as where it goes, where it is sent on to, and by one more word.
for w in start sent-on moved; do run "says-$w-site" --taken <<STEPS
open=$web/taken.html?says#by=$w&site=1&comes=1&$its => $(case $w in moved) echo '~ ?\| web/latep* \| - \| 1/1.*';; *) echo '~ ?\| about:blank \| - \| 1/1.*';; esac)
STEPS
done
run poses --taken <<STEPS
open=$web/taken.html?poses#$its => ~turned: in a process of its own \| $o/taken\.html\?turned# \| - \| 1/2.*
STEPS
# Numbers that are there already, and frames that no page has. The browser goes on, and the list is what it was.
for w in doubles twins orphans hangs deepens; do run "$w" --taken <<STEPS
open=$L?came => came: here | /one/taken.html?came | /one/ | 1/1
open=$web/taken.html?$w#$its => $w: $([ $w = hangs ] && echo as deep as a page || echo sent) | web/taken.html?came# | - | 2/2
back => came: here | /one/taken.html?came | /one/ | 1/2
STEPS
done
run evicts --taken <<STEPS
open=$L?leads#then=evicts&$its => evicts: sent | web/taken.html?came# | - | 2/2
back => leads: here | /one/taken.html?leads# | /one/ | 1/2
js=document.title = window.isKept ? 'as it stood' : 'anew' => as it stood | /one/taken.html?leads# | /one/ | 1/2 || anew | /one/taken.html?leads# | /one/ | 1/2
STEPS
# It may come too late, and the user is at the local page then. If not, the other website stands behind that page, and has not taken its place.
run races --taken <<STEPS
open=$L?leads#then=races&$its => ~(came: here \| http://127\.0\.0\.1:\d+/taken\.html\?came# \| - \| 2/2|leads: here \| /one/taken\.html\?leads# \| /one/ \| 1/2).*
STEPS
run hurries --taken <<STEPS
open=$L?leads#then=hurries&$its => leads: here | /one/taken.html?leads# | /one/ | 1/2 (said hurries: sent)
STEPS
run hears --taken <<STEPS
open=$L?leads#then=hears&$its => hears: listens | web/taken.html?hears# | - | 2/2
back => leads: here | /one/taken.html?leads# | /one/ | 1/2
forward => hears: nothing | web/taken.html?hears# | - | 2/2 (said hears: listens) || hears: nothing | web/taken.html?hears# | - | 2/2
STEPS
# It is asked to go there, so it hears the number and nothing else. The control: of a page of its own site it is told, by the same message.
run hears-own --taken <<STEPS
open=$web/taken.html?came => came: here | web/taken.html?came | - | 1/1
open=$web/taken.html?hears#$its => hears: listens | web/taken.html?hears# | - | 2/2
back => came: here | web/taken.html?came | - | 1/2
forward => hears: where it leads | web/taken.html?hears# | - | 2/2 (said hears: listens) || hears: where it leads | web/taken.html?hears# | - | 2/2
STEPS
for w in reads lists jumps renames; do run "$w" --taken <<STEPS
open=$L?leads#then=$w&$its => $w: $(case $w in jumps) echo sent;; renames) echo its own item;; *) echo nothing;; esac) | web/taken.html?came# | - | 2/2
STEPS
done
run yields --taken <<STEPS
open=$L?yields#then=siblings&$its => yields: waits | /one/taken.html?yields# | /one/ | 1/1
js=second() => siblings: where it leads | web/taken.html?came# | - | 1/2
forward => yields: here | /one/taken.html?yields# | /one/ | 2/2
back => came: here | web/taken.html?came# | - | 1/2
STEPS
# The first half alone. plant.py has the website keep back what its page writes into the entry, and it must learn no more by that.
run tells --taken <<STEPS
open=$L?yields#then=siblings&$its => yields: waits | /one/taken.html?yields# | /one/ | 1/1
js=second() => siblings: where it leads | web/taken.html?came# | - | 1/2
STEPS
run inherits --taken <<STEPS
open=$L?yields#then=inherits&$its => yields: waits | /one/taken.html?yields# | /one/ | 1/1
js=second() => inherits: where it leads | web/taken.html?came# | - | 1/2
STEPS
run clears --taken <<STEPS
open=$L?frames#then=clears&of=taken.html&$its => clears: sent | web/taken.html?came# | - | 3/3
back => frames: second | /one/taken.html?frames# | /one/ | 2/3
STEPS
# Back passes over what the website's script has added: the item left says which frame went on. Where the page is not kept its frame is gone, and the
# item that names it is refused.
run childs --taken <<STEPS
open=$L?frames#then=childs&of=$web/taken.html&$its => childs: sent | web/taken.html?came# | - | 5/5 || childs: sent | web/taken.html?came# | - | 4/4
forget!= => 
back => frames: second | /one/taken.html?frames# | /one/ | 2/5 || frames: second | /one/taken.html?frames# | /one/ | 2/4
STEPS
all
exit 0
