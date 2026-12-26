#!/usr/bin/env python3
# plant.py WEBKITTREE | --list : takes back, behind a number in the environment (WEBKIT_PLANTED=n), each of the walls that takentest.sh asks for. The engine built
# from the planted tree is as it was without the variable. --list: "number deed what", one line each: with that number the deed must turn red, and `near` stay right.
import pathlib, sys
U='Source/WebKit/UIProcess/'; N='Source/WebKit/NetworkProcess/'
HEAD='''
#ifndef IS_PLANTED
#define IS_PLANTED
#include <cstdlib>
static bool planted(int number)
{
    static const int chosen = [] {
        auto* word = getenv("WEBKIT_PLANTED");
        return word ? atoi(word) : 0;
    }();
    return chosen == number;
}
#endif
'''
R=U+'thylacine/LocalFileReader.cpp'; NC=N+'NetworkConnectionToWebProcess.cpp'; W=U+'WebPageProxy.cpp'
# number, deed, what, file, old, new
F=[
 (1,'far','the reader asks no place',R,'if (!process->localPlace().holds(path) ||','if ((!process->localPlace().holds(path) && !planted(1) && !(planted(2) && process->checkURLReceivedFromWebProcess(request.url()))) ||'),
 (1,'before','the reader asks no place',None,None,None),
 (2,'history','the reader trusts WebKit\'s lists',None,None,None),
 (3,'blob','a file becomes a Blob unasked',NC,'here.\n    MESSAGE_CHECK(isFilePathAllowed(fileBackedPath));\n','here.\n    MESSAGE_CHECK(planted(3) || isFilePathAllowed(fileBackedPath));\n'),
 (4,'fileblob','a file becomes a Blob unasked, by the other way',NC,'here.\n    MESSAGE_CHECK(isFilePathAllowed(path));\n','here.\n    MESSAGE_CHECK(planted(4) || isFilePathAllowed(path));\n'),
 (5,'load','the network\'s process loads files','Source/WebCore/platform/network/curl/CurlContext.cpp','    curl_easy_setopt(m_handle, CURLOPT_PROTOCOLS_STR, "http,https");\n','    curl_easy_setopt(m_handle, CURLOPT_PROTOCOLS_STR, planted(5) ? "file,http,https" : "http,https");\n'),
 (5,'load','the network\'s process loads files',N+'NetworkResourceLoader.cpp','    if (!m_connection->namesOnlyAllowedFiles(request)) {\n','    if (!planted(5) && !m_connection->namesOnlyAllowedFiles(request)) {\n'),
 (6,'goes','a page sends its tab to any file',W,'    if (request.url().protocolIsFile() && !mayGoToLocalPage(process, *navigation, request.url())) {\n','    if (request.url().protocolIsFile() && !planted(6) && !mayGoToLocalPage(process, *navigation, request.url())) {\n'),
 (6,'goes','a page sends its tab to any file',W,'    if (!checkURLReceivedFromCurrentOrPreviousWebProcess(process, request.url())) {\n        WEBPAGEPROXY_RELEASE_LOG_ERROR(Process, "Ignoring request to load this main resource because it is outside the sandbox");','    if (!planted(6) && !checkURLReceivedFromCurrentOrPreviousWebProcess(process, request.url())) {\n        WEBPAGEPROXY_RELEASE_LOG_ERROR(Process, "Ignoring request to load this main resource because it is outside the sandbox");'),
 (9,'returns','the leave to show a local page outlives it',W,'            m_localPagesOfBrowser.removeIf(','            if (!planted(9)) m_localPagesOfBrowser.removeIf('),
 (7,'pings','a local picture fetched on the way out ends the process',NC,None,None),
 (8,'links','every store lies where the network\'s process writes',U+'WebsiteData/thylacine/WebsiteDataStoreThylacine.cpp','    return std::ranges::any_of(names, [&](auto known) {\n        return name == known;\n','    return std::ranges::any_of(names, [&](auto known) {\n        return planted(8) || name == known;\n'),
 # The children have no environment but the words of their launcher.
 (0,'','',U+'Launcher/thylacine/ProcessLauncherThylacine.cpp','    words.append(makeString("WTF_numberOfProcessorCores="_s, WTF::numberOfProcessorCores()).utf8());\n','    words.append(makeString("WTF_numberOfProcessorCores="_s, WTF::numberOfProcessorCores()).utf8());\n    if (auto* word = getenv("WEBKIT_PLANTED"))\n        words.append(makeString("WEBKIT_PLANTED="_s, StringView::fromLatin1(word)).utf8());\n'),
]
if sys.argv[1]=='--list':
    seen=set()
    for n,deed,what,*_ in F:
        if n and (n,deed) not in seen: seen.add((n,deed)); print(n,deed,what)
    sys.exit()
root=pathlib.Path(sys.argv[1]); text={}
def edit(f,old,new):
    p=root/f; t=text.setdefault(f,p.read_text()); assert t.count(old)==1,(f,t.count(old),old[:80]); text[f]=t.replace(old,new)
for n,deed,what,f,old,new in F:
    if old: edit(f,old,new)
f=NC; t=text[f]; a=t.index('void NetworkConnectionToWebProcess::loadPing('); b=t.index('\n}\n',a); body=t[a:b]
i=body.index('protocolIsFile()'); assert body.count('protocolIsFile()')==1; text[f]=t[:a]+body.replace('protocolIsFile()','protocolIsFile() && !planted(7)')+t[b:]
for f,t in text.items():
    if 'planted(' not in t: continue
    i=t.rindex('\n#include '); j=t.index('\n',i+1)+1
    while t[j:].startswith('#endif') or t[j:].startswith('#if') and '#include' in t[j:t.index('\n\n',j)]: j=t.index('\n\n',j)+1 # past the last includes behind a condition
    text[f]=t[:j]+HEAD+t[j:]
for f,t in text.items(): (root/f).write_text(t)
print(f'{len(text)} files, {len({n for n,*_ in F if n})} faults planted')
