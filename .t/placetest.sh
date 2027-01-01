#!/bin/bash
# placetest.sh BUILDDIR WEBKITTREE DIR [window]: the rule for whose files a page's process may have read (LocalPlace), asked with a table of addresses, and the one for how much a
# website keeps (OriginQuotaManager) and the one for what a process may change in the browser's own request (NavigationIdentifierPolicy). One program holds each rule as it stands
# (0) and once more with each fault of the lists below; each fault must give at least one wrong answer.
# A tree that has the window's patch is also asked what a link takes along that is opened in a tab of its own (NewTabRequest); with "window" it has to have it. DIR is new. PLACE END with the number of reds.
set -uo pipefail
b=$1 tree=$2; here=$(cd "$(dirname "$0")" && pwd); mkdir "$3" || exit 1; o=$(cd "$3" && pwd); red=script; trap 'echo "PLACE END $red red"' EXIT
python3 - "$tree/Source/WebKit/UIProcess/thylacine" "$o" "${4-}" <<'PY' || exit 1
import pathlib, sys
place, o = map(pathlib.Path, sys.argv[1:3])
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
QUOTA = [
    ('a question makes a count last longer', '        m_quotaCountdown -= size;\n        return true;\n', '        m_quotaCountdown -= size;\n        m_countExpires = MonotonicTime::now() + 400_ms;\n        return true;\n'),
    ('nobody counts again when something has gone', '    m_countExpires = { };\n    m_grantsLeft = 0;\n', ''),
    ('a slow count lasts ten times as long', 'std::min((now - started) * 10, 1_s)', '(now - started) * 10'),
    ('a list is weighed against the whole allowance', 'm_quotaCountdown = m_quota - usage();', 'm_quotaCountdown = m_quota;'),
    ('what is granted from a count is not taken off', '        m_quotaCountdown -= size;\n        return true;\n', '        return true;\n'),
    ('more than the room is granted while a count lasts', '        if (size > m_quotaCountdown)\n            return false;\n        m_quotaCountdown -= size;\n        return true;\n', '        m_quotaCountdown -= size;\n        return true;\n'),
    ('who waits is forgotten when the site goes', '        waiting.takeFirst().callback(Decision::Deny);\n', '        waiting.takeFirst();\n'),
    ('an entry costs its bytes alone', 'std::min(size, m_quota) + costOfEntry;', 'std::min(size, m_quota);'),
    ('small grants never lead to a count', '    --m_grantsLeft;\n', ''),
]
storage = place.parent.parent / 'NetworkProcess/storage'
source, header = (storage / 'OriginQuotaManager.cpp').read_text(), (storage / 'OriginQuotaManager.h').read_text()
lines[1:1] = [f'#include {name}' for name in ('"SizeInMemory.h"', '"QuotaIncreaseRequestIdentifier.h"', '<wtf/CompletionHandler.h>', '<wtf/Deque.h>', '<wtf/Markable.h>', '<wtf/MonotonicTime.h>', '<wtf/SetForScope.h>', '<wtf/TZoneMalloc.h>', '<wtf/TZoneMallocInlines.h>', '<wtf/ThreadSafeWeakPtr.h>')]
lines += ['using WebKit::QuotaIncreaseRequestIdentifier;', 'using WebKit::costOfEntry;']
for n, (what, old, new) in enumerate([('', '', '')] + QUOTA):
    if old: assert source.count(old) + header.count(old) == 1, (what, source.count(old), header.count(old))
    d = o / f'quota{n}'; d.mkdir(); (d / 'OriginQuotaManager.h').write_text(header.replace(old, new) if old else header); (d / 'OriginQuotaManager.cpp').write_text(source.replace(old, new) if old else source)
    lines += [f'#define WebKit Quota{n}', f'#include "{d}/OriginQuotaManager.cpp"', '#undef WebKit']
lines += ['#define EACH_QUOTA(F) ' + ' '.join(f'F({n}, "{what}")' for n, (what, *_) in enumerate(QUOTA, 1))]
POLICY = [
    ('what the user typed is no main page', '        request.setIsTopSite(true);\n', ''),
    ('it has no first party', '        request.setFirstPartyForCookies(request.url());\n', ''),
    ('its first party is the address before the upgrade', 'request.setFirstPartyForCookies(request.url());', 'request.setFirstPartyForCookies(asked->currentRequest().url());'),
    ('the upgrade to https is lost', '            request.setURL(WTF::move(upgraded), request.didFilterLinkDecoration());\n', '            { }\n'),
    ("the process says whose site it is", 'request.sameSiteDisposition() == candidate.sameSiteDisposition() && request == candidate', 'request == candidate'),
    ('nobody looks at the request before the change', 'matches(action.request) && (!action.originalRequest || matches(*action.originalRequest))', 'matches(action.request)'),
    ("one of a link's words stays", '    action.ownerPermissionsPolicy = std::nullopt;\n', ''),
    ("the way back keeps a link's words", '    action.downloadAttribute = String { };\n', '    if (asked->isFromAPIClientRequest())\n        action.downloadAttribute = String { };\n'),
    ("a later question loses a link's words", '    if (!asked || asked->lastNavigationAction() || !action.redirectResponse.isNull())\n', '    if (asked && asked->lastNavigationAction())\n        action.downloadAttribute = String { };\n    if (!asked || asked->lastNavigationAction() || !action.redirectResponse.isNull())\n'),
    ('a local page is asked for anew', ' || asked->currentRequest().url().protocolIsFile())\n        return;\n\n    auto request', ')\n        return;\n\n    auto request'),
    ('a redirect after the first question ends the load', 'return !asked->lastNavigationAction() && (', 'return ('),
    ('two hosts are two sites', 'WebCore::RegistrableDomain { action.request.url() } != WebCore::RegistrableDomain { url }', 'action.request.url().host() != url.host()'),
]
source = (place / 'NavigationIdentifierPolicy.h').read_text()
lines[1:1] = ['#include <WebCore/RegistrableDomain.h>', '#include <WebCore/ResourceRequest.h>']
for n, (what, old, new) in enumerate([('', '', '')] + POLICY):
    if old: assert source.count(old) == 1, (what, source.count(old))
    d = o / f'policy{n}'; d.mkdir(); (d / 'NavigationIdentifierPolicy.h').write_text(source.replace(old, new) if old else source)
    lines += [f'#define WebKit Policy{n}', f'#include "{d}/NavigationIdentifierPolicy.h"', '#undef WebKit',
        f'struct Rule{n} {{ static void restore(const auto* asked, auto& action) {{ Policy{n}::restoreBrowserRequest(asked, action); }} static bool drops(const auto* asked, const auto& action) {{ return Policy{n}::shouldDropNavigationID(asked, action); }} }};']
lines += ['#define EACH_POLICY(F) ' + ' '.join(f'F({n}, "{what}")' for n, (what, *_) in enumerate(POLICY, 1))]
LINK = [
    ('a form is opened behind', 'link.httpMethod() != "GET"_s || link.httpBody()', 'link.httpBody()'),
    ('a link has a body', 'link.httpMethod() != "GET"_s || link.httpBody()', 'link.httpMethod() != "GET"_s'),
    ('any address is opened behind', ' || (!url.protocolIsInHTTPFamily() && !url.protocolIsFile())', ''),
    ("the page's process says whose site it is", '        copy.setIsSameSite(false);\n', '        { }\n'),
    ("another site's link becomes the page's own", '        copy.setIsSameSite(false);\n', '        copy.setIsSameSite(false);\n    else\n        copy.setIsSameSite(true);\n'),
    ('two hosts of a site are two sites', '!sameRequestSite<WebCore::RegistrableDomain>(pageURL, url)', 'pageURL.host() != url.host()'),
    ('what a script made has the site of its maker', '!pageURL.isValid() || !pageURL.protocolIsInHTTPFamily() || ', ''),
]
if (place / 'NewTabRequest.h').exists():
    source = (place / 'NewTabRequest.h').read_text(); lines[1:1] = ['#include "RequestSite.h"', '#include <optional>']
    for n, (what, old, new) in enumerate([('', '', '')] + LINK):
        if old: assert source.count(old) == 1, (what, source.count(old))
        d = o / f'link{n}'; d.mkdir(); (d / 'NewTabRequest.h').write_text(source.replace(old, new) if old else source)
        lines += [f'namespace Link{n} {{ using WebKit::sameRequestSite; }}', f'#define WebKit Link{n}', f'#include "{d}/NewTabRequest.h"', '#undef WebKit']
    lines += ['#define EACH_LINK(F) ' + ' '.join(f'F({n}, "{what}")' for n, (what, *_) in enumerate(LINK, 1))]
elif sys.argv[3] == 'window': sys.exit('no NewTabRequest.h: this tree has no window')
(o / 'all.cpp').write_text('\n'.join(lines) + '\n')
PY
cat "$here/placetest.cpp" >> "$o/all.cpp"
bash "$here/storetest.sh" "$b" "$o/all.cpp" "$o/link" | tee "$o/said"; red=$(grep -c '^PLACE RED' "$o/said"); grep -q '^PLACE ok 0 ' "$o/said" && grep -q '^PLACE ok quota 0 ' "$o/said" && [ "$(grep -c '^PLACE ok quota' "$o/said")" = 10 ] && grep -q '^PLACE ok navigation 0 ' "$o/said" && [ "$(grep -c '^PLACE ok navigation' "$o/said")" = 13 ] && { [ ! -e "$o/link0" ] || [ "$(grep -c '^PLACE ok link' "$o/said")" = 8 ]; } || red=$((red + 1))
