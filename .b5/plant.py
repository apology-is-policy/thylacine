#!/usr/bin/env python3
# plant.py WEBKITTREE | --list : takes back, behind a number in the environment (WEBKIT_PLANTED=n), each of the walls that takentest.sh asks for. The engine built
# from the planted tree is as it was without the variable. --list: "number deed what", one line each: with that number the deed must turn red, and `near` stay right.
# A deed that begins with walk: is a run of walktest.sh.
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
B=U+'WebBackForwardList.cpp'; V=U+'ProvisionalPageProxy.cpp'; PO=U+'WebProcessPool.cpp'; I='Source/WebKit/Shared/WebBackForwardListItem.cpp'; R=U+'thylacine/LocalFileReader.cpp'; NC=N+'NetworkConnectionToWebProcess.cpp'; W=U+'WebPageProxy.cpp'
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
 (9,'returns','the leave to show a local page serves again',W,'        m_leave = std::nullopt;\n        return true;\n','        if (!planted(9))\n            m_leave = std::nullopt;\n        return true;\n'),
 (9,'returns','the leave to show a local page serves again',W,'    if (m_leave && m_leave->first == navigation.navigationID() && ','    if (m_leave && (planted(9) || planted(26) || m_leave->first == navigation.navigationID()) && '),
 (9,'returns','the leave to show a local page serves again',W,'        m_sessionHistoryTraversalQueue->cancel();\n    m_leave = std::nullopt;\n','        m_sessionHistoryTraversalQueue->cancel();\n    if (!planted(9))\n        m_leave = std::nullopt;\n'),
 (7,'pings','the network\'s process answers for a file by the way no page takes',NC,'    MESSAGE_CHECK(namesOnlyAllowedFiles(loadParameters.request));\n','    MESSAGE_CHECK(planted(7) || namesOnlyAllowedFiles(loadParameters.request));\n'),
 (8,'links','every store lies where the network\'s process writes',U+'WebsiteData/thylacine/WebsiteDataStoreThylacine.cpp','    return std::ranges::any_of(names, [&](auto known) {\n        return name == known;\n','    return std::ranges::any_of(names, [&](auto known) {\n        return planted(8) || name == known;\n'),
 # The history. A website names a file in its item, in a new one, and by the ways that a commit has.
 (10,'walk:rewrites','an item may name any file',B,'    if (!m_handlingProvisionalMessage && !messageCheckItemURLs(frameState, process))\n','    if (!m_handlingProvisionalMessage && !planted(10) && !planted(17) && !planted(42) && !messageCheckItemURLs(frameState, process))\n'),
 (10,'walk:rewrites','an item may name any file',B,'isPage && !mayHaveShown(process, frameState))','isPage && !planted(10) && !planted(17) && !planted(42) && !mayHaveShown(process, frameState))'),
 (11,'walk:adds','a new item may name any file',B,'    if (!messageCheckItemURLs(navigatedFrameState, process))\n','    if (!planted(11) && !messageCheckItemURLs(navigatedFrameState, process))\n'),
 (11,'walk:adds','a new item may name any file',B,'        if (!mayHaveShown(process, completeState))\n','        if (!planted(11) && !mayHaveShown(process, completeState))\n'),
 (12,'walk:redirects','a commit writes the history',W,'MESSAGE_CHECK_BASE(!redirectReplaceFrameState, connection);','MESSAGE_CHECK_BASE(planted(12) || !redirectReplaceFrameState, connection);'),
 (13,'walk:commits','a page may say that it shows any file',W,'    MESSAGE_CHECK(process, mayBeAddressOf(process, request.url()));\n','    MESSAGE_CHECK(process, planted(13) || mayBeAddressOf(process, request.url()));\n'),
 # What a process hears of an item that is not its own, and by which way.
 (14,'walk:reads','a website hears all of a local page\'s item',B,'        return item->stateFor(WebProcessProxy::fromConnection(connection), WTF::move(state));\n','        return planted(14) ? WTF::move(state) : item->stateFor(WebProcessProxy::fromConnection(connection), WTF::move(state));\n'),
 (14,'walk:lists','a website hears all of a local page\'s item',None,None,None),
 (15,'walk:hears','the browser tells a page all of the item that it is to ask for',W,'        return item->stateFor(processForTheFrameItem(targetFrameItem), WTF::move(state));\n','        return planted(15) ? WTF::move(state) : item->stateFor(processForTheFrameItem(targetFrameItem), WTF::move(state));\n'),
 (16,'walk:hurries','what the last page still wanted in the history goes on',W,'provisionalPage->process().localPlace().isGiven())\n        m_sessionHistoryTraversalQueue->cancel();','provisionalPage->process().localPlace().isGiven())\n        planted(16) ? void() : m_sessionHistoryTraversalQueue->cancel();'),
 (17,'walk:lends','a local page\'s process shows what another one\'s item names',PO,'    if (item && item->isClosedTo(process))\n','    if (item && !planted(17) && item->isClosedTo(process))\n'),
 (17,'walk:lends','a local page\'s process shows what another one\'s item names',PO,'    bool isOwn = item ? ','    bool isOwn = planted(17) ? true : item ? '),
 (17,'walk:lends','a local page\'s process shows what another one\'s item names',B,'    bool isPage = frameItem == &item->mainFrameItem();\n','    bool isPage = frameItem == &item->mainFrameItem();\n        // The website keeps back what its page writes when it is left.\n        if ((planted(17) || planted(42)) && item->url().startsWith("blob:"_s))\n            return;\n'),
 # What a process does to an item that is not its own.
 (18,'walk:jumps','a website goes to any item',B,'    if (isClosedTo(itemID, WebProcessProxy::fromConnection(connection)))\n        return completionHandler(rawCounts());\n','    if (!planted(18) && isClosedTo(itemID, WebProcessProxy::fromConnection(connection)))\n        return completionHandler(rawCounts());\n'),
 (19,'walk:clears','a website clears any item',B,'    if (isClosedTo(itemID, WebProcessProxy::fromConnection(connection)))\n        return;\n','    if (!planted(19) && isClosedTo(itemID, WebProcessProxy::fromConnection(connection)))\n        return;\n'),
 (20,'walk:renames','a website gives the frames of every item other numbers',B,'        if (process && entry->isClosedTo(*process))\n','        if (process && !planted(20) && entry->isClosedTo(*process))\n'),
 # What a page says that its address is.
 (21,'walk:says-script','a page may name any file, by script',W,'    MESSAGE_CHECK(process, !frame->isMainFrame() || mayBeAddressOf(process, url));\n#endif\n    MESSAGE_CHECK_URL(process, url);\n','    MESSAGE_CHECK(process, planted(21) || !frame->isMainFrame() || mayBeAddressOf(process, url));\n#endif\n    MESSAGE_CHECK_URL(process, url);\n'),
 (22,'walk:says-part','a page may name any file, by a part of itself',W,'    MESSAGE_CHECK(m_legacyMainFrameProcess, !frame->isMainFrame() || mayBeAddressOf(m_legacyMainFrameProcess, url));\n','    MESSAGE_CHECK(m_legacyMainFrameProcess, planted(22) || !frame->isMainFrame() || mayBeAddressOf(m_legacyMainFrameProcess, url));\n'),
 (23,'walk:says-start','a page may name any file, as what it begins to load',W,'    MESSAGE_CHECK(process, !frame->isMainFrame() || (mayBeAddressOf(process, url)','    MESSAGE_CHECK(process, planted(23) || !frame->isMainFrame() || (mayBeAddressOf(process, url)'),
 (24,'walk:says-moved','a page may name any file, as where it was sent on',W,'    MESSAGE_CHECK_URL(process, url);\n#if PLATFORM(THYLACINE)\n    MESSAGE_CHECK(process, !frame->isMainFrame() || mayBeAddressOf(process, url));\n','    MESSAGE_CHECK_URL(process, url);\n#if PLATFORM(THYLACINE)\n    MESSAGE_CHECK(process, planted(24) || !frame->isMainFrame() || mayBeAddressOf(process, url));\n'),
 # Which process gets a page, and which place.
 (27,'walk:width','a place is as wide as the last one',PO,'    if (url.protocolIsFile() && place.isGiven() && (','    if (url.protocolIsFile() && !planted(27) && place.isGiven() && ('),
 (42,'still:lends','the list lets a website\'s item name a local page\'s Blob',None,None,None),
 (28,'walk:childs','a frame\'s state goes to the process that has the page\'s place',V,'    UNUSED_PARAM(navigation);\n    Ref frameItem = item.mainFrameItem();\n','    Ref frameItem = planted(28) && navigation.targetFrameItem() ? *navigation.targetFrameItem() : item.mainFrameItem();\n'),
 (29,'walk:floods','a page may ask as much as it likes',R,'+ weight > mostWaiting) {','+ weight > mostWaiting && !planted(29)) {'),
 (30,'walk:library','the reader gives what the engine keeps',R,' isInLibrary(path))\n        path = { };\n',' (isInLibrary(path) && !planted(30)))\n        path = { };\n'),
 (31,'walk:worker','a service worker sends a local page anywhere',U+'Network/NetworkProcessProxy.cpp','    if (!url.protocolIsInHTTPFamily() || process->localPlace().isGiven())\n','    if (!planted(31) && (!url.protocolIsInHTTPFamily() || process->localPlace().isGiven()))\n'),
 (32,'walk:asks','a page is ended for a link that leads nowhere',W,'    if (!mayBeAddressOf(process, request.url()))\n        return completionHandler({ });\n','    if (!planted(32) && !mayBeAddressOf(process, request.url()))\n        return completionHandler({ });\n'),
 (33,'walk:plain','a local page shares its process with a website',PO,'        if (!mayTakePage(process, sourceProcess, page, navigation)) {\n','        if (!planted(33) && !mayTakePage(process, sourceProcess, page, navigation)) {\n'),
 (34,'walk:pushes','the addresses that a page gave itself fall apart',B,'    if (!before)\n        return;\n','    if (!before || planted(34))\n        return;\n'),
 (35,'walk:keeps','a load that never came keeps the page\'s item',B,'        entry->takeBackFrom(process);\n','        planted(35) ? void() : entry->takeBackFrom(process);\n'),
 (36,'walk:chooses','the network\'s process is not told of a file that was chosen before it knew the page',U+'Network/NetworkProcessProxy.cpp','    parameters.allowedFilePaths = copyToVector(webProcessProxy.pathsForNetworkProcess());\n','    if (!planted(36))\n        parameters.allowedFilePaths = copyToVector(webProcessProxy.pathsForNetworkProcess());\n'),
 # A local page that gives its place in the history to a website.
 (37,'walk:tells','a website gets the other addresses of the local page that it came after',I,'    return m_isReplaced ? std::nullopt : before;\n','    return m_isReplaced && !planted(37) ? std::nullopt : before;\n'),
 (37,'walk:tells','a website gets the other addresses of the local page that it came after',I,'        return m_isOfLocalPage ? process.localPlace().hasWebsite() : isLocal;\n','        return m_isOfLocalPage ? process.localPlace().hasWebsite() && !planted(37) : isLocal;\n'),
 (37,'walk:tells','a website gets the other addresses of the local page that it came after',B,'        bool isPage = frameItem == &item->mainFrameItem();\n','        // A process of the website\'s that says that its page is here, and not yet which one.\n        if ((planted(37) || planted(41)) && item->holdsAnotherPage())\n            return;\n        bool isPage = frameItem == &item->mainFrameItem();\n'),
 (37,'walk:tells','a website gets the other addresses of the local page that it came after',I,'    if (!isClosedTo(process) && !m_holdsAnotherPage && ','    if (!isClosedTo(process) && (!m_holdsAnotherPage || planted(37)) && '),
 (41,'still:tells','a website keeps back what its page writes into the entry of the local page that it came after',B,'planted(41)','planted(41)'),
 (38,'walk:inherits','a website finds the frames of the local page that it came after',B,'        if (item->holdsAnotherPage()) {\n','        if (item->holdsAnotherPage() && !planted(38)) {\n'),
 (40,'walk:frames','a page writes into the entry before the one that its frame made','Source/WebCore/loader/HistoryController.cpp','    if (frame.isMainFrame())\n        return;\n    for (RefPtr<Frame> other','    if (frame.isMainFrame() || planted(40))\n        return;\n    for (RefPtr<Frame> other'),
 (39,'walk:plain','the words in a form are gone when the page is loaded anew','Source/WebCore/loader/FrameLoader.cpp','            if (frame->isMainFrame())\n                history().saveDocumentAndScrollState();\n','            if (frame->isMainFrame() && !planted(39))\n                history().saveDocumentAndScrollState();\n'),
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
for f,t in text.items():
    if 'planted(' not in t: continue
    i=t.rindex('\n#include '); j=t.index('\n',i+1)+1
    while t[j:].startswith('#endif') or t[j:].startswith('#if') and '#include' in t[j:t.index('\n\n',j)]: j=t.index('\n\n',j)+1 # past the last includes behind a condition
    text[f]=t[:j]+HEAD+t[j:]
for f,t in text.items(): (root/f).write_text(t)
print(f'{len(text)} files, {len({n for n,*_ in F if n})} faults planted')
