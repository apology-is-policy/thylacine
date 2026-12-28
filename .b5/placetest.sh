#!/bin/bash
# placetest.sh BUILDDIR WEBKITTREE DIR: the rule for whose files a page's process may have read (LocalPlace), asked with a table of addresses. One program holds the
# rule as it stands (0) and once more with each fault of the list below; each fault must give at least one wrong answer. DIR is new. PLACE END with the number of reds.
set -uo pipefail
b=$1 tree=$2; here=$(cd "$(dirname "$0")" && pwd); mkdir "$3" || exit 1; o=$(cd "$3" && pwd); red=script; trap 'echo "PLACE END $red red"' EXIT
python3 - "$tree/Source/WebKit/UIProcess/thylacine" "$o" <<'PY' || exit 1
import pathlib, sys
place, o = map(pathlib.Path, sys.argv[1:])
FAULTS = [
    ('a path is compared as it is written', 'FileSystem::lexicallyNormal(path)', 'String { path }'),
    ('a path may hold a zero', 'path.contains(char16_t { 0 })', 'false'),
    ("a website's Blob is nobody's", "return !url.path().startsWith(\"null/\"_s) && !url.path().startsWith(\"file:\"_s);", 'return false;'),
    ('a process with a place shows a website', 'return !isGiven();\n    if', 'return true;\n    if'),
    ('one that has shown something gets a place', 'isFresh && !m_hasWebsite', '!m_hasWebsite'),
    ('one that ran a website gets a place', 'isFresh && !m_hasWebsite', 'isFresh'),
    ('a place is changed for the next page', 'protocolIsFile() && !isGiven() && !m_hasWebsite', 'protocolIsFile() && !m_hasWebsite'),
    ('a website is forgotten', 'protocolIsFile() && !isGiven() && !m_hasWebsite', 'protocolIsFile() && !isGiven()'),
    ("a Blob's address says whose it is", ' || (url.protocolIsBlob() && !isOwnBlob)', ''),
    ('a process that showed a Blob is as good as new', ' || (page.protocolIsBlob() && !isGiven())', ''),
    ('a local page may lie anywhere', '        return holds(url);\n', '        return true;\n'),
    ('a local page was a website', 'return !isGiven() || !isFromElsewhere(url);', 'return true;'),
    ("a directory's name is cut short", "    if (!place.isNull() && !place.endsWith('/'))\n        place = makeString(place, '/');\n", ''),
    ('the root is a place', '''place.isNull() || place == "/"_s || !path.startsWith(place)''', 'place.isNull() || !path.startsWith(place)'),
    ('a directory without the page is its place', '''place.isNull() || place == "/"_s || !path.startsWith(place)''', '''place.isNull() || place == "/"_s'''),
    ('a page in the root has the root', 'return place == "/"_s ? path : place;', 'return place;'),
    ('a process with a place counts as a website\'s', '    if (!isGiven())\n        m_hasWebsite = true;\n', '    m_hasWebsite = true;\n'),
    ("a page's own name is the start of another's", "m_place.endsWith('/') ? plainPath.startsWith(m_place) : plainPath == m_place", 'plainPath.startsWith(m_place)'),
]
source, header = (place / 'LocalPlace.cpp').read_text(), (place / 'LocalPlace.h').read_text()
lines = ['#include "config.h"', '#include <wtf/FileSystem.h>', '#include <wtf/URL.h>', '#include <wtf/text/MakeString.h>', '#include <wtf/text/WTFString.h>']
for n, (what, old, new) in enumerate([('', '', '')] + FAULTS):
    if old: assert source.count(old) == 1, (what, source.count(old))
    d = o / str(n); d.mkdir(); (d / 'LocalPlace.h').write_text(header); (d / 'LocalPlace.cpp').write_text(source.replace(old, new) if old else source)
    lines += [f'#define WebKit Place{n}', f'#include "{d}/LocalPlace.cpp"', '#undef WebKit']
lines += ['#define EACH(F) ' + ' '.join(f'F({n}, "{what}")' for n, (what, *_) in enumerate(FAULTS, 1))]
(o / 'all.cpp').write_text('\n'.join(lines) + '\n')
PY
cat "$here/placetest.cpp" >> "$o/all.cpp"
bash "$here/storetest.sh" "$b" "$o/all.cpp" "$o/link" | tee "$o/said"; red=$(grep -c '^PLACE RED' "$o/said"); grep -q '^PLACE ok 0 ' "$o/said" || red=$((red + 1))
