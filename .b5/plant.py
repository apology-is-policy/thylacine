#!/usr/bin/env python3
# plant.py WEBKITTREE | --list | --reads : takes back, behind a number in the environment (WEBKIT_PLANTED=n), each of the walls that takentest.sh asks for. The engine built
# from the planted tree is as it was without the variable. --list: "number deed what", one line each: with that number the deed must turn red, and `near` stay right.
# --reads: what the red run of a deed with walk: has to read.
# A deed that begins with walk: is a run of walktest.sh, one that begins with litter: a leg of littertest.sh.
import pathlib, sys
U='Source/WebKit/UIProcess/'; N='Source/WebKit/NetworkProcess/'
HEAD='''
#ifndef IS_PLANTED
#define IS_PLANTED
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
static bool planted(int number)
{
    static const int chosen = [] {
        auto* word = getenv("WEBKIT_PLANTED");
        return word ? atoi(word) : 0;
    }();
    return chosen == number;
}
// The same, and says that this place was reached.
[[maybe_unused]] static bool reached(int number, const char* what)
{
    if (planted(number))
        fprintf(stderr, "REACHED %d %s\\n", number, what);
    return planted(number);
}
// The disk is as slow as the addresses say (?slow=MS), until somebody reads what has no such number.
[[maybe_unused]] static void slowDisk(const char* query, bool isRead = true)
{
    static std::atomic<bool> isServed;
    static std::atomic<int> left { 40000 };
    int slow = 0;
    sscanf(query, "slow=%d", &slow);
    if (slow && !isServed && (left -= slow) >= 0)
        usleep(slow * 1000);
    if (!slow && isRead)
        isServed = true;
}
#endif
'''
B=U+'WebBackForwardList.cpp'; V=U+'ProvisionalPageProxy.cpp'; PO=U+'WebProcessPool.cpp'; I='Source/WebKit/Shared/WebBackForwardListItem.cpp'; R=U+'thylacine/LocalFileReader.cpp'; NC=N+'NetworkConnectionToWebProcess.cpp'; SM=N+'storage/NetworkStorageManager.cpp'; W=U+'WebPageProxy.cpp'; L=N+'NetworkResourceLoader.cpp'
CC=N+'storage/CacheStorageCache.cpp'; CM=N+'storage/CacheStorageManager.cpp'; CR=N+'storage/CacheStorageRegistry.cpp'; DS=N+'storage/CacheStorageDiskStore.cpp'; WC='Source/WebKit/WebProcess/Cache/WebCacheStorageConnection.cpp'; DO='Source/WebCore/Modules/cache/DOMCacheStorage.cpp'
WD=U+'WebsiteData/thylacine/WebsiteDataStoreThylacine.cpp'
# number, deed, what, file, old, new
F=[
 (1,'far','the reader asks no place',R,'if (!process->localPlace().holds(path) ||','if ((!process->localPlace().holds(path) && !planted(1) && !(planted(2) && process->checkURLReceivedFromWebProcess(request.url()))) ||'),
 (1,'before','the reader asks no place',None,None,None),
 (2,'history','the reader trusts WebKit\'s lists',None,None,None),
 (3,'blob','a file becomes a Blob unasked',NC,'here.\n    MESSAGE_CHECK(isFilePathAllowed(fileBackedPath));\n','here.\n    MESSAGE_CHECK(planted(3) || isFilePathAllowed(fileBackedPath));\n'),
 (4,'fileblob','a file becomes a Blob unasked, by the other way',NC,'here.\n    MESSAGE_CHECK(isFilePathAllowed(path));\n','here.\n    MESSAGE_CHECK(planted(4) || isFilePathAllowed(path));\n'),
 (5,'load','the network\'s process loads files','Source/WebCore/platform/network/curl/CurlContext.cpp','    curl_easy_setopt(m_handle, CURLOPT_PROTOCOLS_STR, "http,https");\n','    curl_easy_setopt(m_handle, CURLOPT_PROTOCOLS_STR, planted(5) ? "file,http,https" : "http,https");\n'),
 (5,'load','the network\'s process loads files',L,'    if (!m_connection->namesOnlyAllowedFiles(request) || m_connection->isLocalBlobOfAnother(request.url())) {\n','    if ((!planted(5) && !m_connection->namesOnlyAllowedFiles(request)) || (!planted(43) && !planted(52) && m_connection->isLocalBlobOfAnother(request.url()))) {\n'),
 (5,'load','the network\'s process loads files',L,'    if (!protect(connectionToWebProcess())->namesOnlyAllowedFiles(originalRequest())) {\n','    if (!planted(5) && !protect(connectionToWebProcess())->namesOnlyAllowedFiles(originalRequest())) {\n'),
 (6,'goes','a page sends its tab to any file',W,'    if (request.url().protocolIsFile() && !mayGoToLocalPage(process, *navigation, request.url())) {\n','    if (request.url().protocolIsFile() && !planted(6) && !mayGoToLocalPage(process, *navigation, request.url())) {\n'),
 (6,'goes','a page sends its tab to any file',W,'    if (!checkURLReceivedFromCurrentOrPreviousWebProcess(process, request.url())) {\n        WEBPAGEPROXY_RELEASE_LOG_ERROR(Process, "Ignoring request to load this main resource because it is outside the sandbox");','    if (!planted(6) && !checkURLReceivedFromCurrentOrPreviousWebProcess(process, request.url())) {\n        WEBPAGEPROXY_RELEASE_LOG_ERROR(Process, "Ignoring request to load this main resource because it is outside the sandbox");'),
 (9,'returns','the leave to show a local page serves again',W,'        m_leave = std::nullopt;\n        return true;\n','        if (!planted(9))\n            m_leave = std::nullopt;\n        return true;\n'),
 (9,'returns','the leave to show a local page serves again',W,'    if (m_leave && m_leave->first == navigation.navigationID() && ','    if (m_leave && (planted(9) || planted(26) || m_leave->first == navigation.navigationID()) && '),
 (9,'returns','the leave to show a local page serves again',W,'        m_sessionHistoryTraversalQueue->cancel();\n    m_leave = std::nullopt;\n','        m_sessionHistoryTraversalQueue->cancel();\n    if (!planted(9) && !planted(26))\n        m_leave = std::nullopt;\n'),
 (26,'walk:overtakes','the leave to show a local page serves another question than its own',None,None,None),
 (7,'pings','the network\'s process answers for a file by the way no page takes',NC,'    MESSAGE_CHECK(namesOnlyAllowedFiles(loadParameters.request));\n','    MESSAGE_CHECK(planted(7) || namesOnlyAllowedFiles(loadParameters.request));\n'),
 (8,'links','every store lies where the network\'s process writes',U+'WebsiteData/thylacine/WebsiteDataStoreThylacine.cpp','    return std::ranges::any_of(names, [&](auto known) {\n        return name == known;\n','    return std::ranges::any_of(names, [&](auto known) {\n        return planted(8) || name == known;\n'),
 # The history. A website names a file in its item, in a new one, and by the ways that a commit has.
 (10,'walk:rewrites','an item may name any file',B,'    if (!m_handlingProvisionalMessage && !messageCheckItemURLs(frameState, process))\n','    if (!m_handlingProvisionalMessage && !planted(10) && !planted(17) && !planted(42) && !messageCheckItemURLs(frameState, process))\n'),
 (10,'walk:rewrites','an item may name any file',B,'if (isPage && !mayHaveShown(process, frameState))\n','if (isPage && !planted(10) && !planted(17) && !planted(42) && !planted(52) && !mayHaveShown(process, frameState))\n'),
 (11,'walk:adds','a new item may name any file',B,'    if (!messageCheckItemURLs(navigatedFrameState, process))\n','    if (!planted(11) && !messageCheckItemURLs(navigatedFrameState, process))\n'),
 (11,'walk:adds','a new item may name any file',B,'isTreeFor(completeState, *completeState->itemID, numbers) || !mayHaveShown(process, completeState))','isTreeFor(completeState, *completeState->itemID, numbers) || (!planted(11) && !mayHaveShown(process, completeState)))'),
 (12,'walk:redirects','a commit writes the history',W,'MESSAGE_CHECK_BASE(!redirectReplaceFrameState, connection);','MESSAGE_CHECK_BASE(planted(12) || !redirectReplaceFrameState, connection);'),
 (13,'walk:commits','a page may say that it shows any file',W,'    MESSAGE_CHECK(process, frame->isMainFrame() ? mayBeThereAt(process, request.url()) : mayBeAddressOf(process, request.url()));\n','    MESSAGE_CHECK(process, planted(13) || (frame->isMainFrame() ? mayBeThereAt(process, request.url()) : mayBeAddressOf(process, request.url())));\n'),
 # What a process hears of an item that is not its own, and by which way.
 (14,'walk:reads','a website hears all of a local page\'s item',B,'        return item->stateFor(WebProcessProxy::fromConnection(connection), WTF::move(state));\n','        return planted(14) ? WTF::move(state) : item->stateFor(WebProcessProxy::fromConnection(connection), WTF::move(state));\n'),
 (14,'walk:lists','a website hears all of a local page\'s item',None,None,None),
 (15,'walk:hears','the browser tells a page all of the item that it is to ask for',W,'        return item->stateFor(processForTheFrameItem(targetFrameItem), WTF::move(state));\n','        return planted(15) ? WTF::move(state) : item->stateFor(processForTheFrameItem(targetFrameItem), WTF::move(state));\n'),
 (16,'walk:hurries','what the last page still wanted in the history goes on',W,'provisionalPage->process().localPlace().isGiven())\n        m_sessionHistoryTraversalQueue->cancel();','provisionalPage->process().localPlace().isGiven())\n        planted(16) ? void() : m_sessionHistoryTraversalQueue->cancel();'),
 (17,'walk:lends','a local page\'s process shows what another one\'s item names',PO,'    if (item && item->isClosedTo(process))\n','    if (item && !planted(17) && item->isClosedTo(process))\n'),
 (17,'walk:lends','a local page\'s process shows what another one\'s item names',PO,'    bool isOwn = item ? ','    bool isOwn = planted(17) ? true : planted(52) && item ? item->belongsTo(process.coreProcessIdentifier()) : item ? '),
 (17,'walk:lends','a local page\'s process shows what another one\'s item names',B,'    bool isPage = frameItem == &item->mainFrameItem();\n','    bool isPage = frameItem == &item->mainFrameItem();\n        // The website keeps back what its page writes when it is left.\n        if ((planted(17) || planted(42)) && item->url().startsWith("blob:"_s))\n            return;\n'),
 # What a process does to an item that is not its own.
 (18,'walk:jumps','a website goes to any item',B,'    if (isClosedTo(itemID, WebProcessProxy::fromConnection(connection)))\n        return completionHandler(rawCounts());\n','    if (!planted(18) && isClosedTo(itemID, WebProcessProxy::fromConnection(connection)))\n        return completionHandler(rawCounts());\n'),
 (19,'walk:clears','a website clears any item',B,'        if (!item || item->isClosedTo(WebProcessProxy::fromConnection(connection)) || item->holdsAnotherPage())\n','        if (!item || (!planted(19) && (item->isClosedTo(WebProcessProxy::fromConnection(connection)) || item->holdsAnotherPage())))\n'),
 (20,'walk:renames','a website gives the frames of every item other numbers',B,'        if (process && entry->isClosedTo(*process))\n','        if (process && !planted(20) && entry->isClosedTo(*process))\n'),
 # What a page says that its address is.
 (21,'walk:says-script','a page may name any file, by script',W,'    MESSAGE_CHECK(process, !frame->isMainFrame() || mayBeAddressOf(process, url));\n    url = addressToBelieve(process, *frame, url);\n#endif\n    MESSAGE_CHECK_URL(process, url);\n','    MESSAGE_CHECK(process, planted(21) || !frame->isMainFrame() || mayBeAddressOf(process, url));\n    if (!planted(21))\n        url = addressToBelieve(process, *frame, url);\n#endif\n    MESSAGE_CHECK_URL(process, url);\n'),
 (22,'walk:says-part','a page may name any file, by a part of itself',W,'    MESSAGE_CHECK(m_legacyMainFrameProcess, !frame->isMainFrame() || mayBeAddressOf(m_legacyMainFrameProcess, url));\n    url =','    MESSAGE_CHECK(m_legacyMainFrameProcess, planted(22) || !frame->isMainFrame() || mayBeAddressOf(m_legacyMainFrameProcess, url));\n    if (!planted(22))\n        url ='),
 (23,'walk:says-start','a page may name any file, as what it begins to load',W,'    MESSAGE_CHECK(process, !frame->isMainFrame() || (mayBeAddressOf(process, url)','    MESSAGE_CHECK(process, planted(23) || !frame->isMainFrame() || (mayBeAddressOf(process, url)'),
 (24,'walk:says-moved','a page may name any file, as where it was sent on',W,'    MESSAGE_CHECK_URL(process, url);\n#if PLATFORM(THYLACINE)\n    MESSAGE_CHECK(process, !frame->isMainFrame() || mayBeAddressOf(process, url));\n','    if (!planted(24))\n        MESSAGE_CHECK_URL(process, url);\n#if PLATFORM(THYLACINE)\n    MESSAGE_CHECK(process, planted(24) || !frame->isMainFrame() || mayBeAddressOf(process, url));\n'),
 # Which process gets a page, and which place.
 (27,'walk:width','a place is as wide as the last one',PO,'    if (!place.isGiven() || (process.hasCommittedAnyProvisionalLoads() ','    if (planted(27) || planted(52) || !place.isGiven() || (process.hasCommittedAnyProvisionalLoads() '),
 (42,'still:lends','the list lets a website\'s item name a local page\'s Blob',None,None,None),
 (28,'walk:childs','a frame\'s state goes to the process that has the page\'s place',V,'    UNUSED_PARAM(navigation);\n    Ref frameItem = item.mainFrameItem();\n','    Ref frameItem = planted(28) && navigation.targetFrameItem() ? *navigation.targetFrameItem() : item.mainFrameItem();\n'),
 (29,'walk:floods','a page may ask as much as it likes',R,'+ weight > mostWaiting) {','+ weight > mostWaiting && !planted(29)) {'),
 (30,'walk:library','the reader gives what the engine keeps',R,' isInLibrary(path))\n        path = { };\n',' (isInLibrary(path) && !planted(30)))\n        path = { };\n'),
 (31,'walk:worker','a service worker sends a local page anywhere',U+'Network/NetworkProcessProxy.cpp','    if (!url.protocolIsInHTTPFamily() || process->localPlace().isGiven())\n','    if (!planted(31) && (!url.protocolIsInHTTPFamily() || process->localPlace().isGiven()))\n'),
 (32,'walk:asks','a page is ended for a link that leads nowhere',W,'    if (!mayBeAddressOf(process, request.url()))\n        return completionHandler({ });\n','    if (!planted(32) && !mayBeAddressOf(process, request.url()))\n        return completionHandler({ });\n'),
 (33,'walk:plain','a local page shares its process with a website',PO,'        if (!mayTakePage(process, sourceProcess, page, navigation)) {\n','        if (!planted(33) && !mayTakePage(process, sourceProcess, page, navigation)) {\n'),
 (34,'walk:pushes','the addresses that a page gave itself fall apart',B,'    if (auto before = item ? item->wasShownBy(process) : std::nullopt) {\n','    if (auto before = item ? item->wasShownBy(process) : std::nullopt; before && !planted(34)) {\n'),
 (35,'walk:keeps','a load that never came keeps the page\'s item',B,'        entry->takeBackFrom(process);\n','        planted(35) ? void() : entry->takeBackFrom(process);\n'),
 (36,'walk:chooses','the network\'s process is not told of a file that was chosen before it knew the page',U+'Network/NetworkProcessProxy.cpp','    parameters.allowedFilePaths = copyToVector(webProcessProxy.pathsForNetworkProcess());\n','    if (!planted(36))\n        parameters.allowedFilePaths = copyToVector(webProcessProxy.pathsForNetworkProcess());\n'),
 # A local page that gives its place in the history to a website.
 (37,'walk:tells','a website gets the other addresses of the local page that it came after',I,'    return before && !m_isReplaced ? before->process : std::nullopt;\n','    return before && (!m_isReplaced || planted(37)) ? before->process : std::nullopt;\n'),
 (37,'walk:tells','a website gets the other addresses of the local page that it came after',I,'        return m_isOfLocalPage ? process.localPlace().hasWebsite() : isLocal;\n','        return m_isOfLocalPage ? process.localPlace().hasWebsite() && !planted(37) : isLocal;\n'),
 (37,'walk:tells','a website gets the other addresses of the local page that it came after',B,'        bool isPage = frameItem == &item->mainFrameItem();\n','        // A process of the website\'s that says that its page is here, and not yet which one.\n        if ((planted(37) || planted(41)) && item->holdsAnotherPage())\n            return;\n        bool isPage = frameItem == &item->mainFrameItem();\n'),
 (37,'walk:tells','a website gets the other addresses of the local page that it came after',I,'    return !isClosedTo(process) && !m_holdsAnotherPage && ','    return !isClosedTo(process) && (!m_holdsAnotherPage || planted(37)) && '),
 (41,'still:tells','a website keeps back what its page writes into the entry of the local page that it came after',B,'planted(41)','planted(41)'),
 (38,'walk:inherits','a website finds the frames of the local page that it came after',B,'        if (item->holdsAnotherPage()) {\n','        if (item->holdsAnotherPage() && !planted(38)) {\n'),
 (40,'walk:frames','a page writes into the entry before the one that its frame made','Source/WebCore/loader/HistoryController.cpp','    if (frame.isMainFrame())\n        return;\n    for (RefPtr<Frame> other','    if (frame.isMainFrame() || planted(40))\n        return;\n    for (RefPtr<Frame> other'),
 (39,'walk:plain','the words in a form are gone when the page is loaded anew','Source/WebCore/loader/FrameLoader.cpp','            if (frame->isMainFrame())\n                history().saveDocumentAndScrollState();\n','            if (frame->isMainFrame() && !planted(39))\n                history().saveDocumentAndScrollState();\n'),
 # Whose a Blob is, by its name.
 (43,'walk:takes','a local page shows a Blob that another process has given its Blob\'s name',None,None,None),
 (44,'walk:names','a Blob is put in the place of another','Source/WebCore/platform/network/BlobRegistryImpl.cpp','    if (m_blobs.contains(url))\n','    if (!planted(44) && m_blobs.contains(url))\n'),
 (44,'walk:names','a Blob is put in the place of another','Source/WebKit/NetworkProcess/NetworkConnectionToWebProcess.cpp','    return !url.hasFragmentIdentifier() && !session.blobRegistry().blobDataFromURL(url);\n','    return !url.hasFragmentIdentifier() && (planted(44) || planted(68) || !session.blobRegistry().blobDataFromURL(url));\n'),
 (67,'walk:swaps','a website takes the name of a local page\'s Blob away','Source/WebKit/NetworkProcess/NetworkConnectionToWebProcess.cpp','    if (!m_blobURLs.remove({ url, topOrigin }))\n','    if (!m_blobURLs.remove({ url, topOrigin }) && !planted(67))\n'),
 (68,'walk:swaps','a website counts as the maker of a Blob whose name it only repeats',None,None,None),
 (69,'walk:swaps','a website lets go of a Blob that only others hold','Source/WebKit/NetworkProcess/NetworkConnectionToWebProcess.cpp','    if (!m_blobURLHandles.contains({ url, topOrigin }))\n','    if (!m_blobURLHandles.contains({ url, topOrigin }) && !planted(69))\n'),
 (70,'walk:revokes','a page\'s own Blob is a stranger\'s once its name is taken back','Source/WebKit/NetworkProcess/NetworkConnectionToWebProcess.cpp','!blob->value && !m_blobsInUse.contains(blob->key))\n','!blob->value && (planted(70) || !m_blobsInUse.contains(blob->key)))\n'),
 # What the browser tells the next process of the page before it, and whose place that one gets.
 (45,'walk:tells','a website is told all of the item whose place it gets',W,'SetCurrentHistoryItemForReattach(currentItem->stateFor(provisionalPage->process(), currentItem->copyMainFrameStateWithChildren())));','SetCurrentHistoryItemForReattach(planted(45) ? currentItem->copyMainFrameStateWithChildren() : currentItem->stateFor(provisionalPage->process(), currentItem->copyMainFrameStateWithChildren())));'),
 (46,'walk:races','a website sends another one to the place of the local page that the tab has just gone to',W,'        if ((shown && shown->isClosedTo(process)) || (from && from->isClosedTo(process))) {\n','        if (!planted(46) && ((shown && shown->isClosedTo(process)) || (from && from->isClosedTo(process)))) {\n'),
 (46,'walk:races','a website sends another one to the place of the local page that the tab has just gone to',W,'        if (currentItem != navigation->fromItem())\n','        if (!planted(46) && currentItem != navigation->fromItem())\n'),
 # The list stands at the page that is to come, and it comes only then: a moment that is held open for 46, and for the control, which has the wall.
 (46,'walk:races','a website sends another one to the place of the local page that the tab has just gone to','Source/WebKit/WebProcess/WebCoreSupport/WebLocalFrameLoaderClient.cpp','    webPage->send(Messages::WebPageProxy::DidCommitLoadForFrame(','    if ((planted(46) || planted(65)) && frame->isMainFrame())\n        WTF::sleep(Seconds::fromMilliseconds(300));\n    webPage->send(Messages::WebPageProxy::DidCommitLoadForFrame('),
 (46,'walk:races','a website sends another one to the place of the local page that the tab has just gone to',B,'item && item != currentItem())\n        goToItem(*item);\n','item && item != currentItem() && !planted(46))\n        goToItem(*item);\n'),
 (82,'walk:drops','a page that comes when its entry has gone gets none',B,'    else if (!isInList)\n        addItem(','    else if (!isInList && !planted(82))\n        addItem('),
 (82,'walk:drops-reload','a page that comes when its entry has gone gets none',None,None,None),
 (65,'still:races','a page comes long after the list stands there',None,None,None),
 # What a Blob is made of, and whose a load is.
 (83,'walk:copies','a website gives a local page\'s Blob a name of its own',NC,'    if (!isBlobNameFree(*session, url) || isLocalBlobOfAnother(srcURL))\n        return;\n#endif\n    m_blobURLs.add({ url, topOrigin });\n','    if (!isBlobNameFree(*session, url) || (!planted(83) && isLocalBlobOfAnother(srcURL)))\n        return;\n#endif\n    m_blobURLs.add({ url, topOrigin });\n'),
 (84,'walk:copies','a website\'s Blob has a local page\'s for a part',NC,'part.type() == BlobPart::Type::Blob && isLocal','part.type() == BlobPart::Type::Blob && !planted(84) && isLocal'),
 (85,'walk:copies','a website takes a piece of a local page\'s Blob',NC,'    if (!isBlobNameFree(*session, url) || isLocalBlobOfAnother(srcURL))\n        return;\n#endif\n    m_blobURLs.add({ url, std::nullopt });\n    session->blobRegistry().registerInternalBlobURLForSlice(','    if (!isBlobNameFree(*session, url) || (!planted(85) && isLocalBlobOfAnother(srcURL)))\n        return;\n#endif\n    m_blobURLs.add({ url, std::nullopt });\n    session->blobRegistry().registerInternalBlobURLForSlice('),
 (86,'walk:copies','a website hears how large a local page\'s Blob is',NC,'    if (isLocalBlobOfAnother(url))\n        return completionHandler(0);\n','    if (!planted(86) && isLocalBlobOfAnother(url))\n        return completionHandler(0);\n'),
 (87,'walk:copies','a website hears of what kind a local page\'s Blob is',NC,'    if (isLocalBlobOfAnother(url))\n        return completionHandler(emptyString());\n','    if (!planted(87) && isLocalBlobOfAnother(url))\n        return completionHandler(emptyString());\n'),
 (88,'walk:sends','a website sends a local page\'s Blob along',NC,'            return !isLocalBlobOfAnother(blob->url);\n','            return planted(88) || !isLocalBlobOfAnother(blob->url);\n'),
 (89,'walk:intrudes','a frame\'s question changes the address of its user\'s way back',W,'        if (!frame.isMainFrame() || (named && named->processID() != process->coreProcessIdentifier()))\n','        if (!planted(89) && (!frame.isMainFrame() || (named && named->processID() != process->coreProcessIdentifier())))\n'),
 (90,'still:fails','a page says that its user\'s way back has failed, and goes on with it all the same',W,'    if (!navigationID || !frame.isMainFrame())\n        return std::nullopt;\n    RefPtr navigation','    if (!navigationID || !frame.isMainFrame())\n        return std::nullopt;\n    if (planted(90))\n        return navigationID;\n    RefPtr navigation'),
 (91,'walk:reloads-out','a new process that has heard of a local page runs a website',W,'    protect(legacyMainFrameProcess())->willShow(URL { currentItem->url() }','    if (!planted(91))\n        protect(legacyMainFrameProcess())->willShow(URL { currentItem->url() }'),
 (92,'walk:restores-out','a new process that has heard of a local page runs a website',W,'        process->willShow(URL { item->url() }','        if (!planted(92))\n            process->willShow(URL { item->url() }'),
 (93,'walk:goes-out','a website hears in the origins which local page asked',W,'            asker->securityOrigin = SecurityOrigin::createOpaque();\n            asker->topOrigin = SecurityOrigin::createOpaque();\n','            if (!planted(93)) {\n                asker->securityOrigin = SecurityOrigin::createOpaque();\n                asker->topOrigin = SecurityOrigin::createOpaque();\n            }\n'),
 (94,'walk:goes-out','a website hears which local page sent the load on',W,'    if (isKeptBack(URL { parameters.clientRedirect','    if (!planted(94) && isKeptBack(URL { parameters.clientRedirect'),
 (96,'walk:replaces-push','a page that takes another\'s place counts for the entry where the list stands',B,'    if (!shown)\n        shown = WTF::move(replaced);\n','    if (!shown && !planted(96))\n        shown = WTF::move(replaced);\n'),
 (97,'walk:writes-on','what a page writes while another one is on its way is lost',I,'    if (!m_before || m_before->process != process','    if (planted(97) || !m_before || m_before->process != process'),
 (98,'walk:says-blob','a website names a Blob of a local page as its address',W,'    bool isLocal = url.protocolIsFile() || (url.protocolIsBlob()','    bool isLocal = url.protocolIsFile() || (!planted(98) && url.protocolIsBlob()'),
 # Numbers and trees.
 (47,'walk:doubles','two items get one number',B,'        if (WebBackForwardListItem::itemForID(*completeState->itemID) || !isTreeFor(','        if ((!planted(47) && WebBackForwardListItem::itemForID(*completeState->itemID)) || !isTreeFor('),
 (48,'walk:twins','a new item\'s frames may have any numbers',B,'!isTreeFor(completeState, *completeState->itemID, numbers) ||','(!planted(48) && !isTreeFor(completeState, *completeState->itemID, numbers)) ||'),
 (48,'walk:orphans','a new item\'s frames may have any numbers, or none',None,None,None),
 (49,'walk:hangs','frames may hang below each other without end',B,'|| !mayHangBelow(*item, frameItemID, frameState))','|| (!planted(49) && !mayHangBelow(*item, frameItemID, frameState)))'),
 (49,'walk:orphans','a frame without a number may hang below a page',None,None,None),
 (50,'walk:deepens','a message may hold lists in lists without end','Source/WebKit/Platform/IPC/Decoder.cpp','    return m_level > 128;\n','    return m_level > 128 && !planted(50);\n'),
 # Where a local page is.
 (51,'walk:hears','a website is told where the local page before it is',I,'    itsNumbers->urlString = itsNumbers->originalURLString = aboutBlankURL().string();\n','    itsNumbers->urlString = itsNumbers->originalURLString = planted(51) ? state->urlString : aboutBlankURL().string();\n'),
 (51,'walk:lists','a website is told where the local page before it is',None,None,None),
 (52,'walk:lends-late','a process that was for a local page shows what a website\'s item names',W,'    if (!process->hasCommittedAnyProvisionalLoads() && process->mayShow(URL { item->url() })) {\n','    if (!process->hasCommittedAnyProvisionalLoads() && (planted(52) || process->mayShow(URL { item->url() }))) {\n'),
 (53,'walk:evicts','a website throws away the page that is kept for a local page\'s item',W,'    if (list.isClosedTo(itemID, process))\n        return nullptr;\n','    if (!planted(53) && list.isClosedTo(itemID, process))\n        return nullptr;\n'),
 (54,'walk:weighs','a question that waits keeps all that a page wrote beside it',R,'    parameters.request = ResourceRequest { URL { parameters.request.url() } };\n','    if (planted(54))\n        return;\n    parameters.request = ResourceRequest { URL { parameters.request.url() } };\n'),
 (55,'walk:says-open','a page may name any file, as what a script opened',W,'because the file URL is outside the sandbox");\n        return;\n    }\n#if PLATFORM(THYLACINE)\n    MESSAGE_CHECK(process, !frame->isMainFrame() || mayBeAddressOf(process, url));\n    url =','because the file URL is outside the sandbox");\n        return;\n    }\n#if PLATFORM(THYLACINE)\n    MESSAGE_CHECK(process, !planted(113) || mayBeThereAt(process, url));\n    MESSAGE_CHECK(process, planted(55) || !frame->isMainFrame() || mayBeAddressOf(process, url));\n    if (!planted(55))\n        url ='),
 (56,'walk:says-sent-on','a page may name any file, as where its server sent it',W,'    MESSAGE_CHECK_URL(process, request.url());\n#if PLATFORM(THYLACINE)\n    MESSAGE_CHECK(process, !frame->isMainFrame() || mayBeAddressOf(process, request.url()));\n','    MESSAGE_CHECK_URL(process, request.url());\n#if PLATFORM(THYLACINE)\n    MESSAGE_CHECK(process, planted(56) || !frame->isMainFrame() || mayBeAddressOf(process, request.url()));\n'),
 (57,'walk:keeps','what a process writes before its page has come stays in the item',I,'    protect(mainFrameItem())->takeBack(','    if (!planted(57))\n        protect(mainFrameItem())->takeBack('),
 (71,'walk:stays','the list stands at an entry whose page did not come',W,'navigation->targetItem() == backForwardList().currentItem())))\n        backForwardList().standAtPage();\n','navigation->targetItem() == backForwardList().currentItem())) && !planted(71))\n        backForwardList().standAtPage();\n'),
 (71,'walk:stays-here','the list stands at an entry whose page did not come',None,None,None),
 (72,'walk:overtaken','a page that came does not say where the list stands',W,'target != backForwardList().currentItem() && (!asked || asked == navigationID))\n','target != backForwardList().currentItem() && !planted(72) && (!asked || asked == navigationID))\n'),
 (73,'walk:adds-on','what a page adds comes behind the entry that its user has asked for',B,'    standAtPage();\n    // What a frame','    if (!planted(73))\n        standAtPage();\n    // What a frame'),
 (76,'walk:reloads-on','the page is loaded once more into the entry where the list stands',W,'comes once more.\n    backForwardList().standAtPage();\n','comes once more.\n    if (!planted(76))\n        backForwardList().standAtPage();\n'),
 (79,'walk:ends-on','the list stays at the entry that a page was on the way to when its process ended',W,'then nobody else puts the list back.\n    if (terminationReason != ProcessTerminationReason::NavigationSwap)\n','then nobody else puts the list back.\n    if (terminationReason != ProcessTerminationReason::NavigationSwap && !planted(79))\n'),
 (77,'walk:replaces-on','a page goes on from the entry that its user is on the way to',W,'        if (!item && process.ptr() == m_legacyMainFrameProcess.ptr())\n','        if (!item && process.ptr() == m_legacyMainFrameProcess.ptr() && !planted(77))\n'),
 (78,'walk:leaves-on','a page is kept under the entry that its user was on the way to',W,'    if (RefPtr item = page.backForwardList().itemOfPage())\n','    if (RefPtr item = page.backForwardList().itemOfPage(); item && !planted(78))\n'),
 (74,'walk:adds-on','the list does not know that a page has gone to another entry of its own',B,'shown->mainFrameState().documentSequenceNumber == item->mainFrameState().documentSequenceNumber)\n','shown->mainFrameState().documentSequenceNumber == item->mainFrameState().documentSequenceNumber && !planted(74))\n'),
 (64,'walk:stays','what stood in the item comes back when the next page has long been there',B,'            replaced = entry.ptr();\n        entry->wasShownBy(process);\n','            replaced = entry.ptr();\n        planted(64) ? void() : void(entry->wasShownBy(process));\n'),
 (66,'walk:pushes','an entry that a page makes counts as lent, and goes back to its first moment',B,'        item->wasMadeBy(process);\n','        if (planted(66)) {\n            item->giveTo(process);\n            item->wasWritten(process, true);\n        } else\n            item->wasMadeBy(process);\n'),
 (58,'walk:plain','a website hears the local address that the user asks for',W,'    if (parameters.request.url().protocolIsFile() && isKept','    if (!planted(58) && parameters.request.url().protocolIsFile() && isKept'),
 (63,'walk:pushes','a website hears which local page the tab comes from',W,'    if (parameters.originatingFrame && !isOwn && isKept','    if (!planted(63) && parameters.originatingFrame && !isOwn && isKept'),
 # No fault: the browser says what it sends to a website's process when it holds a word of a local page, or a file's address. walktest.sh wants none. (The scripts of its steps are its own words.)
 # What a killed browser left.
 (59,'litter:many','of a directory only what is read at once goes',WD,'        if (!isAnyGone)\n            return false;\n','        if (!isAnyGone || planted(59))\n            return false;\n'),
 (60,'litter:deep','the way down has no end',WD,'    if (depth == mostDepth)\n','    if (depth == mostDepth && !planted(60))\n'),
 (61,'litter:deep','the lock goes before the rest',WD,'            if (!depth && !strcmp(entry->d_name, lockName.characters()))\n','            if (!depth && !planted(61) && !strcmp(entry->d_name, lockName.characters()))\n'),
 (62,'litter:next','what cannot be cleared away keeps the next browser from its place',WD,'        for (unsigned i = 0; i < 100; ++i) {\n            auto name = i ?','        for (unsigned i = 0; i < (planted(62) ? 1 : 100); ++i) {\n            auto name = i ?'),
 (0,'','',U+'AuxiliaryProcessProxy.cpp','    if (!std::holds_alternative<std::monostate>(asyncReplyHandler) && canSendMessage() && shouldStart','''    if (auto* process = dynamicDowncast<WebProcessProxy>(*this); process && getenv("WEBKIT_TELLS")) {
        auto holds = [&](const char* word) {
            return !std::ranges::search(encoder->span(), std::span { reinterpret_cast<const uint8_t*>(word), strlen(word) }).empty();
        };
        // What a process heard that has shown nothing yet counts as soon as it runs a website.
        static NeverDestroyed<HashMap<uint64_t, Vector<String>>> heard;
        auto number = process->coreProcessIdentifier().toUInt64();
        auto& place = process->localPlace();
        // A local page's process does not hear what a website wrote.
        if (place.isGiven()) {
            heard->remove(number);
            if (holds("of the web"))
                fprintf(stderr, "TOLD of the web: %s\\n", IPC::description(encoder->messageName()).characters());
        } else {
            // Where the pages of a run lie: `taken` where the website was told so for its deed.
            Vector<const char*> words { "precious", "file:///", "blob:null/" };
            if (const char* where = getenv("WEBKIT_TELLS"); *where == '/')
                words.append(where);
            if (encoder->messageName() != IPC::MessageName::WebPage_RunJavaScriptInFrameInScriptWorld) {
                for (auto* word : words) {
                    // The name of a Blob that lay in an entry goes with that entry, to whoever may have it.
                    if (holds(word) && !(*word == 'b' && encoder->messageName() == IPC::MessageName::WebPage_GoToBackForwardItem))
                        heard->ensure(number, [] { return Vector<String> { }; }).iterator->value.append(makeString(*word == '/' ? "the place"_s : String::fromLatin1(word), ": "_s, IPC::description(encoder->messageName())));
                }
            }
            if (place.hasWebsite()) {
                for (auto& line : heard->take(number))
                    fprintf(stderr, "TOLD %s\\n", line.utf8().data());
            }
        }
    }

    if (!std::holds_alternative<std::monostate>(asyncReplyHandler) && canSendMessage() && shouldStart'''),
 # An honest page names its own loads, and for a frame none.
 (0,'','',W,'    return navigation->processID() == process.coreProcessIdentifier() && !(item && item->isClosedTo(process)) ? navigationID : std::nullopt;\n','''    if (const char* tells = getenv("WEBKIT_TELLS"); tells && *tells == '/' && (navigation->processID() != process.coreProcessIdentifier() || (item && item->isClosedTo(process))))
        fprintf(stderr, "TOLD the browser: the number of another's load\\n");
    return navigation->processID() == process.coreProcessIdentifier() && !(item && item->isClosedTo(process)) ? navigationID : std::nullopt;
'''),
 # The children have no environment but the words of their launcher.
 # Who writes what into the history, for one who reads the output of a run.
 (0,'','',B,'        bool isPage = frameItem == &item->mainFrameItem();\n','''        bool isPage = frameItem == &item->mainFrameItem();
        if (getenv("WEBKIT_TELLS"))
            fprintf(stderr, "NOTE process %llu writes %s, %s, may have shown %d, provisional %d, another page %d, is %s\\n", static_cast<unsigned long long>(process->coreProcessIdentifier().toUInt64()), isPage ? "the page" : "a frame",
                frameState->urlString.utf8().data(), mayHaveShown(process, frameState), !!m_handlingProvisionalMessage, item->holdsAnotherPage(), item->url().utf8().data());
'''),
 (0,'','',I,'    m_process = identifier;\n','''    if (getenv("WEBKIT_TELLS"))
        fprintf(stderr, "NOTE process %llu gets %s for %s\\n", static_cast<unsigned long long>(identifier.toUInt64()), url().utf8().data(), nextPage ? nextPage->string().utf8().data() : "its page");
    m_process = identifier;
'''),
 (0,'','',I,'void WebBackForwardListItem::takeBackFrom(const WebProcessProxy& process)\n{\n','''void WebBackForwardListItem::takeBackFrom(const WebProcessProxy& process)
{
    if (getenv("WEBKIT_TELLS"))
        fprintf(stderr, "NOTE process %llu gives back %s: its %d, before %d\\n", static_cast<unsigned long long>(process.coreProcessIdentifier().toUInt64()), url().utf8().data(), belongsTo(process.coreProcessIdentifier()), !!m_before);
'''),
 (0,'','',U+'Launcher/thylacine/ProcessLauncherThylacine.cpp','    words.append(makeString("WTF_numberOfProcessorCores="_s, WTF::numberOfProcessorCores()).utf8());\n','    words.append(makeString("WTF_numberOfProcessorCores="_s, WTF::numberOfProcessorCores()).utf8());\n    if (auto* word = getenv("WEBKIT_PLANTED"))\n        words.append(makeString("WEBKIT_PLANTED="_s, StringView::fromLatin1(word)).utf8());\n'),
 (99,'walk:stores','a local page finds what another has kept in the tab or on this computer',SM,'kept != origin)\n        return connectToStorageArea(','kept != origin && !planted(99))\n        return connectToStorageArea('),
 (99,'walk:joins','the same for a website that names its origin',None,None,None),
 (99,'walk:stores-frames','and for a website in a frame',None,None,None),
 (99,'walk:stores','a page without a site may name all of them',SM,'    if (site.isEmpty())\n','    if (site.isEmpty() && !(planted(99) || planted(100) || planted(101)))\n'),
 (100,'walk:stores',"a local page finds another's databases",SM,'kept != origin)\n        return openDatabase(','kept != origin && !planted(100))\n        return openDatabase('),
 (101,'walk:stores-frames',"a website's frame finds what it has kept in another local page",SM,'kept != origin)\n        return cacheStorageOpenCache(','kept != origin && !planted(101))\n        return cacheStorageOpenCache('),
 (102,'walk:stores','what a local page keeps goes to the disk',SM,'        if (!isOfWebsites(origin))\n            return makeUnique','        if (!isOfWebsites(origin) && !planted(102))\n            return makeUnique'),
 (103,'walk:shares','local pages share a worker wherever they lie',N+'SharedWorker/WebSharedWorkerServerConnection.cpp','    if (!isWebsite(sharedWorkerKey.origin.topOrigin) || sharedWorkerKey.origin.clientOrigin.protocol() == "file"_s)\n','    if (!planted(103) && ((!planted(140) && !isWebsite(sharedWorkerKey.origin.topOrigin)) || sharedWorkerKey.origin.clientOrigin.protocol() == "file"_s))\n'),
 (106,'still:stores-frames',"a website's frame asks for what the website keeps as a page, and the network's process refuses that",U+'WebPreferences.cpp','#if !PLATFORM(THYLACINE) // Here a website in a frame keeps its things apart from what it keeps as a page, as with the modern APIs.\n','    if (planted(106) || planted(107)) {\n'),
 (106,'still:stores-frames',"a website's frame asks for what the website keeps as a page, and the network's process refuses that",U+'WebPreferences.cpp','static_cast<uint32_t>(WebCore::StorageBlockingPolicy::AllowAll));\n#endif\n','static_cast<uint32_t>(WebCore::StorageBlockingPolicy::AllowAll));\n    }\n'),
 (107,'walk:pries',"the network's process asks nobody whose local storage it opens",SM,'    return isSiteAllowedForConnection(connection.uniqueID(), site);\n','    if (planted(107))\n        return true;\n    return isSiteAllowedForConnection(connection.uniqueID(), site);\n'),
 (107,'walk:pries-locally','the same for a local page',None,None,None),
 (107,'walk:stores-framed','and for a frame',None,None,None),
 (107,'walk:embeds','a frame of that site in the page changes nothing about it',None,None,None),
 (107,'walk:embeds-locally','the same for a local page',None,None,None),
 # A non-http address that carries a website's host gives a process that website. (review 6 F1, the grant gate; mayBeThereAt is fault 109's, not here.)
 (126,'walk:pries-about','a non-http address that carries a website\'s host gives a process that website',U+'Network/NetworkProcessProxy.cpp','    if (!firstPartyForCookies.domain().isEmpty() && firstPartyForCookies.protocol() != "http"_s && firstPartyForCookies.protocol() != "https"_s)\n        return completionHandler();\n','    if (!planted(126) && !firstPartyForCookies.domain().isEmpty() && firstPartyForCookies.protocol() != "http"_s && firstPartyForCookies.protocol() != "https"_s)\n        return completionHandler();\n'),
 (126,'walk:pries-data','the same by a data address that carries a host',None,None,None),
 (24,'walk:says-moved','a page may name any file, as where it was sent on',W,'    if (frame->isMainFrame() && !mayBeThereAt(process, url))\n        return;\n','    if (!planted(24) && frame->isMainFrame() && !mayBeThereAt(process, url))\n        return;\n'),
 (126,'walk:pries-about-locally','the same for a local page',None,None,None),
 (109,'walk:says-part-site','a website says that its page is at another one',W,'    return mayBeAddressOf(process, url) && (!isOfWebsite ||','    return mayBeAddressOf(process, url) && (planted(109) || !isOfWebsite ||'),
 (109,'walk:says-open-site','the same, as what a script opened',None,None,None),
 (110,'walk:poses','the history brings a process another website',PO,'(site.protocol() == "http"_s || site.protocol() == "https"_s) && !process.isOnlyFor(','!planted(110) && !(planted(112) && (!process.hasCommittedAnyProvisionalLoads() || process.hasGoneTo(url))) && (site.protocol() == "http"_s || site.protocol() == "https"_s) && !process.isOnlyFor('),
 (111,'walk:listens','whoever names an origin hears its pages talk',N+'NetworkBroadcastChannelRegistry.cpp','    return process && isOfWebsites(origin)\n','    if (planted(111))\n        return true;\n    return process && isOfWebsites(origin)\n'),
 (111,'walk:listens-locally','the same for a local page and a website',None,None,None),
 # A process is for one website, and what its page says of others is not believed, and nobody ended for it.
 (109,'walk:says-start-site','the same, as where it is going',None,None,None),
 (109,'walk:says-sent-on-site','the same, as where it is sent on to',None,None,None),
 (109,'walk:says-moved-site','the same, by another word',None,None,None),
 (88,'walk:sends-loads','a website sends a local page\'s Blob along',None,None,None),
 (112,'walk:crosses-over','a process that a redirect leads on is for both websites',None,None,None),
 (113,'walk:writes','a website is ended for a window that a frame of another one writes into',None,None,None),
 (114,'walk:opens','a website is told which local page has opened it',W,'opener.url().protocolIsInHTTPFamily() || (opener.url()','planted(114) || opener.url().protocolIsInHTTPFamily() || (opener.url()'),
 (120,'still:parts','an address that the user gives does not part two windows: WebKit itself parts them too',PO,'        bool isFromUser = navigation','        bool isFromUser = !planted(120) && navigation'),
 (121,'walk:sends-loads','a local page\'s Blob goes out in the body of a load',NC,'    if (!namesOnlyAllowedFiles(loadParameters.request))\n        return { };\n','    if (!planted(121) && !namesOnlyAllowedFiles(loadParameters.request))\n        return { };\n'),
 (135,'walk:remembers','what the disk has of a website\'s answers is for every website','Source/WebCore/platform/network/ResourceRequestBase.cpp','#if !PLATFORM(THYLACINE)\n    // Here every website has its own part, whatever a page\'s process says of its settings.\n    if (!m_shouldBlockThirdPartyStorage)\n        return emptyString();\n#endif\n','    if (planted(135))\n        return "everybody"_s;\n'),
 # Workers.
 (115,'walk:works-quietly','a worker of a website runs in the process of a local page',PO,'    serviceWorkerPageIdentifier = std::nullopt;\n','    if (!planted(115))\n        serviceWorkerPageIdentifier = std::nullopt;\n'),
 (116,'walk:works','a page asks for a worker in the name of another process',N+'ServiceWorker/WebSWServerConnection.cpp','    if (jobData.isFromServiceWorkerPage || jobData.connectionIdentifier() != identifier() || (client && client->processIdentifier() != identifier()) || !isWebsite(jobData.topOrigin)) {\n','    if ((!planted(115) && !planted(116) && (jobData.isFromServiceWorkerPage || jobData.connectionIdentifier() != identifier() || (client && client->processIdentifier() != identifier()))) || !isWebsite(jobData.topOrigin)) {\n'),
 (116,'still:works-quietly','the same, and the browser does not look at that name',None,None,None),
 (118,'walk:meddles','every process has every worker forgotten',N+'ServiceWorker/WebSWServerConnection.cpp','    RefPtr connection = m_networkConnectionToWebProcess.get();\n    return connection && protect(','    if (planted(118))\n        return true;\n    RefPtr connection = m_networkConnectionToWebProcess.get();\n    return connection && protect('),
 (118,'walk:speaks','every process speaks to every worker',None,None,None),
 (119,'walk:finishes','every process hands in the script of every worker',N+'ServiceWorker/WebSWServerConnection.cpp','    if (jobDataIdentifier.connectionIdentifier == identifier() && isOfThis(key))\n','    if (planted(119) || (jobDataIdentifier.connectionIdentifier == identifier() && isOfThis(key)))\n'),
 (127,'walk:loads-ahead','a worker never gets the answer that was loaded ahead for it',N+'ServiceWorker/ServiceWorkerFetchTask.cpp','!WorkerOwnership::mayUseNavigationPreload(asked.get(), loader))\n','planted(127) || !WorkerOwnership::mayUseNavigationPreload(asked.get(), loader))\n'),
 (186,'walk:loads-ahead-busy','an event gets what was loaded ahead before it knows its number','Source/WebCore/workers/service/context/ServiceWorkerFetch.cpp','        event->setNavigationPreloadIdentifier(fetchIdentifier);\n        globalScope.addFetchEvent({ connectionIdentifier, fetchIdentifier }, event.get());\n','        if (!planted(186))\n            event->setNavigationPreloadIdentifier(fetchIdentifier);\n        globalScope.addFetchEvent({ connectionIdentifier, fetchIdentifier }, event.get());\n        if (planted(186))\n            event->setNavigationPreloadIdentifier(fetchIdentifier);\n'),
 (128,'walk:controls','a page\'s process becomes a client of another website\'s worker',N+'ServiceWorker/WebSWServerConnection.cpp','        if (!registration || !isOfThis(registration->key()))\n','        if (!registration || (!planted(128) && !isOfThis(registration->key())))\n'),
 (134,'walk:routes','the load says whose caches a worker\'s route leads to',N+'ServiceWorker/ServiceWorkerFetchTask.cpp','    auto origin = originOfWorker;\n','    auto origin = planted(134) && loader.parameters().topOrigin && loader.parameters().sourceOrigin ? WebCore::ClientOrigin { loader.parameters().topOrigin->data(), loader.parameters().sourceOrigin->data() } : originOfWorker;\n'),
 # What lies in memory.
 (122,'walk:fills','what lies in memory counts as nothing',N+'storage/OriginQuotaManager.cpp','        m_usage = m_getUsageFunction();\n        m_quotaCountdown = std::min(','        m_usage = planted(122) ? 0 : m_getUsageFunction();\n        m_quotaCountdown = std::min('),
 (122,'walk:fills-website','the same for a website, where nothing is kept',None,None,None),
 (123,'walk:fills','the tab\'s own store has no end',SM,'    if (storageArea->type() == StorageAreaBase::Type::Memory) {\n','    if (!planted(123) && storageArea->type() == StorageAreaBase::Type::Memory) {\n'),
 (124,'walk:fills','what is written again takes its place again','Source/WebCore/Modules/indexeddb/server/SQLiteMemoryIDBBackingStore.cpp','        db->executeCommand("PRAGMA auto_vacuum = FULL"_s);\n','        if (!planted(124))\n            db->executeCommand("PRAGMA auto_vacuum = FULL"_s);\n'),
 (129,'walk:fills-index','an index\'s keys count for nothing','Source/WebCore/Modules/indexeddb/server/UniqueIDBDatabase.cpp','    uint64_t sizeOfRow = 12 + estimateSize(key);\n','    if (planted(129)) return completionHandler(true);\n    uint64_t sizeOfRow = 12 + estimateSize(key);\n'),
 (130,'walk:fills-cache','a said size is credited for what lies in the cache',N+'storage/CacheStorageCache.cpp','    auto bytes = sizeInMemory(record.request, record.options, record.referrer, record.responseData, record.responseBody);\n','    if (planted(130)) {\n        record.info.setSize(record.responseBodySize);\n        return;\n    }\n    auto bytes = sizeInMemory(record.request, record.options, record.referrer, record.responseData, record.responseBody);\n'),
 (130,'walk:fills-cache','a said size is credited for what lies in the cache',N+'storage/CacheStorageMemoryStore.cpp','        record.responseBodySize = std::max(record.responseBodySize, sizeInMemory(record.request, record.options, record.referrer, record.responseData, record.responseBody));\n','        if (!planted(130)) record.responseBodySize = std::max(record.responseBodySize, sizeInMemory(record.request, record.options, record.referrer, record.responseData, record.responseBody));\n'),
 (131,'walk:fills-again','what is replaced in the cache is paid back while it is still there',N+'storage/CacheStorageCache.cpp','            if (!manager->isMemoryStore())\n                credit = current->size();\n','            if (planted(131) || !manager->isMemoryStore())\n                credit = current->size();\n'),
 (132,'walk:fills-ports','each port of a website has room of its own in memory',CR,'    if (topOrigin.protocol() != "http"_s && topOrigin.protocol() != "https"_s)\n        return topOrigin;\n    return { "https"_s,','    if (planted(132) || (topOrigin.protocol() != "http"_s && topOrigin.protocol() != "https"_s))\n        return topOrigin;\n    return { "https"_s,'),
 (133,'walk:fills-frame','the databases of another website\'s frame lie in memory and count as on the disk',N+'storage/IDBStorageManager.cpp','    m_quotaCheckFunction(size, m_path.isEmpty() || identifier.isTransient(), WTF::move(completionHandler));\n','    m_quotaCheckFunction(size, m_path.isEmpty() || (!planted(133) && identifier.isTransient()), WTF::move(completionHandler));\n'),
 # Every page's process reads the table of visited addresses.
 (0,'','',U+'VisitedLinkStore.cpp','    addVisitedLinkHash(linkHash);\n','    if (getenv("WEBKIT_TELLS") && WebProcessProxy::fromConnection(connection)->localPlace().isGiven())\n        fprintf(stderr, "TOLD every process: that a local page was opened\\n");\n    addVisitedLinkHash(linkHash);\n'),
 (104,'walk:goes-out','every process can ask which local pages were opened',U+'VisitedLinkStore.cpp','localPlace().isGiven())\n        return;\n','localPlace().isGiven() && !planted(104))\n        return;\n'),
 (104,'walk:goes-out','every process can ask which local pages were opened','Source/WebKit/WebProcess/WebPage/VisitedLinkTableController.cpp','    if (page.mainFrameURL().protocolIsFile()) {\n','    if (page.mainFrameURL().protocolIsFile() && !planted(104)) {\n'),
 # The cures of the reviews 7 to 9, each with the walk that is for it.
 (136,'walk:activates-again','a worker that found no host once is never activated','Source/WebCore/workers/service/server/SWServerWorker.cpp','        if (!m_isActivateEventFired && !m_activationRunPending) {\n','        if (!planted(136) && !m_isActivateEventFired && !m_activationRunPending) {\n'),
 (137,'walk:installs-again','an installation whose host has gone stands before all later ones','Source/WebCore/workers/service/server/SWServer.cpp','    if (auto job = worker.installationJob()) {\n        worker.setInstallationJob(std::nullopt);\n','    if (auto job = worker.installationJob(); job && !planted(137)) {\n        worker.setInstallationJob(std::nullopt);\n'),
 (138,'walk:leaves-shared','a host that no shared worker came to keeps its place',N+'SharedWorker/WebSharedWorkerServerToContextConnection.cpp','    if (m_sharedWorkerObjects.isEmpty() && !m_idleTerminationTimer.isActive())\n','    reached(138, "a host has come");\n    if (m_sharedWorkerObjects.isEmpty() && !m_idleTerminationTimer.isActive() && !reached(138, "nobody waits for the host"))\n'),
 (139,'walk:idle-install','an installation without a page has no end','Source/WebCore/workers/service/server/SWServer.cpp','    if (!host || host->installationTimeExpired())\n        return false;\n','    if (!host || (!planted(139) && host->installationTimeExpired()))\n        return false;\n'),
 (139,'walk:idle-install','an installation without a page has no end','Source/WebCore/workers/service/server/SWServer.cpp','        if (host->installationTimeExpired()) {\n','        if (!planted(139) && host->installationTimeExpired()) {\n'),
 (140,'walk:sandbox-worker','a page that is no website\'s by its own word shares a worker',None,None,None),
 (141,'walk:counted-local','the disk keeps answers for local pages',L,'    if (!hasWebsitePartition(request.firstPartyForCookies()))\n        return false;\n#endif\n    if (originalRequest().cachePolicy()','    if (!planted(141) && !hasWebsitePartition(request.firstPartyForCookies()))\n        return false;\n#endif\n    if (originalRequest().cachePolicy()'),
 (141,'walk:counted-local','the disk keeps answers for local pages',N+'cache/NetworkCache.cpp','    if (!hasWebsitePartition(request.firstPartyForCookies()) || storageKey.partition().isEmpty())\n','    if (!planted(141) && (!hasWebsitePartition(request.firstPartyForCookies()) || storageKey.partition().isEmpty()))\n'),
 (154,'walk:fills-names','the names of caches count for nothing',N+'storage/CacheStorageManager.cpp','        m_quotaCheckFunction(name.sizeInBytes() + 1, ','        m_quotaCheckFunction((planted(154) ? 0 : name.sizeInBytes()) + 1, '),
 (154,'walk:fills-names','the names of caches count for nothing',N+'storage/CacheStorageManager.cpp','    for (auto& cache : m_caches)\n        result += cache->memorySize() + cache->name().sizeInBytes() + costOfEntry;\n','    for (auto& cache : m_caches)\n        result += cache->memorySize() + (planted(154) ? 0 : cache->name().sizeInBytes()) + costOfEntry;\n'),
 (142,'walk:fills-vary','an answer may vary on any number of names',N+'storage/CacheStorageRecord.h','{ return m_varyHeaders.size() > 256; }','{ return !planted(142) && m_varyHeaders.size() > 256; }'),
 (144,'walk:clears-in-turn','who asks for a clearing during another one is forgotten',N+'cache/NetworkCache.cpp','            if (it->value.completions.isEmpty()) {\n','            if (it->value.completions.isEmpty() || reached(144, "who waits is forgotten")) {\n'),
 (144,'walk:clears-in-turn','who asks for a clearing during another one is forgotten',N+'cache/NetworkCache.cpp','    if (result.isNewEntry)\n        startPartitionClear(','    reached(144, result.isNewEntry ? "a clearing begins" : "a clearing waits");\n    if (result.isNewEntry)\n        startPartitionClear('),
 (145,'walk:reopens-cache','what lay in a cache in memory stays there without its list',N+'storage/CacheStorageCache.cpp','        if (manager->isMemoryStore())\n            return removeAllRecords();\n','        if (!planted(145) && manager->isMemoryStore())\n            return removeAllRecords();\n'),
 (143,'walk:saves-together','two changes of one cache run beside each other',WC,'                while (it != window.waiting.end() && m_activeChanges.contains(it->identifier))\n','                while (!planted(143) && !planted(149) && it != window.waiting.end() && m_activeChanges.contains(it->identifier))\n'),
 (143,'walk:saves-together','two changes of one cache run beside each other',CC,'    while (!m_activeChange && !m_waitingChanges.isEmpty())\n','    while ((planted(143) || !m_activeChange) && !m_waitingChanges.isEmpty())\n'),
 (149,'walk:saves-forty','sixteen saves may wait, and a page does not hold them back',CC,'    if (m_waitingChanges.size() >= 1024 || ','    if (m_waitingChanges.size() >= (planted(149) ? 16 : 1024) || '),
 (146,'walk:installs-without-page','an installation goes with the page that asked for it','Source/WebCore/workers/service/server/SWServerJobQueue.cpp','                if (worker && worker->installationJob() == job.identifier()) {\n','                if (!planted(146) && worker && worker->installationJob() == job.identifier()) {\n'),
 (146,'walk:updates-without-page','the same with the worker that asked for it',None,None,None),
 (147,'walk:many-caches','each cache on the disk has a thread',N+'storage/CacheStorageDiskStore.cpp','    auto index = key.isEmpty() ? 0u : ','    if (planted(147))\n        return WorkQueue::create("planted"_s);\n    auto index = key.isEmpty() ? 0u : '),
 (148,'walk:many-caches','a website has any number of caches',CM,'            if (m_caches.size() + m_removedCaches.size() + m_batch.size() >= 1024 || ','            if ((!planted(148) && m_caches.size() + m_removedCaches.size() + m_batch.size() >= 1024) || '),
 (150,'walk:saves-before-leaving','what a page saves goes with it',WC,'        if (m_connectedIdentifierCounters.add(identifier).isNewEntry)\n            RefPtr { m_connection }','        if (!planted(150) && m_connectedIdentifierCounters.add(identifier).isNewEntry)\n            RefPtr { m_connection }'),
 (150,'walk:saves-before-leaving','what a page saves goes with it',WC,'        if (m_connectedIdentifierCounters.remove(identifier))\n            channel.send(','        if (!planted(150) && m_connectedIdentifierCounters.remove(identifier))\n            channel.send('),
 (150,'walk:saves-before-leaving','what a page saves goes with it',CC,'    if (isBusy() || !m_isInitialized)\n        return;\n','    if ((isBusy() && !reached(150, "a cache is closed while it is busy")) || !m_isInitialized)\n        return;\n'),
 (150,'walk:saves-before-leaving','what a page saves goes with it',N+'storage/CacheStorageManager.cpp','    if (RefPtr cache = m_registry->cache(cacheIdentifier); cache && cache->isBusy())\n','    if (RefPtr cache = m_registry->cache(cacheIdentifier); cache && cache->isBusy() && !reached(150, "nobody holds a cache that is busy"))\n'),
 (152,'walk:repairs-cache','a save over an entry reads the old body, and a damaged one stays for good',CC,'    m_store->readRecordHeaders(targetRecordInfos, WTF::move(readRecordsCallback));\n','    if (planted(152))\n        m_store->readRecords(targetRecordInfos, WTF::move(readRecordsCallback));\n    else\n        m_store->readRecordHeaders(targetRecordInfos, WTF::move(readRecordsCallback));\n'),
 (153,'walk:restarts-shared','a host of shared workers outlives the network\'s process',U+'Network/NetworkProcessProxy.cpp','            if (process->isForWorkers() && process->isRunningSharedWorkers() && ','            if (!planted(153) && process->isForWorkers() && process->isRunningSharedWorkers() && '),
 (155,'walk:saves-inline','a body that got smaller leaves its old file',DS,'            if (!FileSystem::deleteFile(blobPath) && FileSystem::fileExists(blobPath))\n                continue;\n','            if (!planted(155) && !FileSystem::deleteFile(blobPath) && FileSystem::fileExists(blobPath))\n                continue;\n'),
 (155,'walk:reads-during-save','a new body is written into the file of the old one, which somebody reads',DS,'FileSystem::FileAccessPermission::User, { }, true);\n                if (!blob ||','FileSystem::FileAccessPermission::User, { }, !planted(155));\n                if (!blob ||'),
 (156,'walk:deletes-while-opening','a removed cache goes although somebody is just opening it',N+'storage/CacheStorageManager.cpp','#if PLATFORM(THYLACINE)\n    if (storageLocked())\n        return;\n    if (RefPtr cache = m_registry','#if PLATFORM(THYLACINE)\n    if (!planted(156) && storageLocked())\n        return;\n    if (RefPtr cache = m_registry'),
 (157,'walk:leaves-during-start','an installation waits for the answer of a page that has gone','Source/WebCore/workers/service/server/SWServerJobQueue.cpp','    if (worker->installationRequesterGone())\n','    if (!planted(157) && worker->installationRequesterGone())\n'),
 (158,'walk:leaves-before-reply','the same when the page goes after it was asked','Source/WebCore/workers/service/server/SWServerJobQueue.cpp','                    continueInstall = worker.get() == registration->installingWorker();\n','                    continueInstall = !planted(158) && worker.get() == registration->installingWorker();\n'),
 (159,'walk:repairs-header','an entry whose record is gone can never be saved again',CC,'            if (!previous && !manager->isMemoryStore()) {\n','            if (!planted(159) && !planted(152) && !previous && !manager->isMemoryStore()) {\n'),
 # The disk is as slow as the addresses say (?slow=MS), until somebody reads what has no such number.
 (168,'still:reads-beside','a slow disk, and a page that sends all its reads at once',DS,'            auto recordFile = recordFilePathWithDirectory(directory, recordInfo.key());\n            auto fileData = SafeFileData::read(recordFile);\n#if PLATFORM(THYLACINE)\n','            auto recordFile = recordFilePathWithDirectory(directory, recordInfo.key());\n            if (planted(160) || planted(164) || planted(168) || planted(183) || planted(169) || planted(171) || planted(172))\n                slowDisk(recordInfo.url().query().utf8().data());\n            auto fileData = SafeFileData::read(recordFile);\n#if PLATFORM(THYLACINE)\n'),
 (168,'still:reads-beside-frames','a slow disk',None,None,None),
 (183,'still:measures-beside','a slow disk with one queue',DS,'                size += record->info.size();\n                if (mode == Scan::Index) {','                if (planted(183) || planted(173))\n                    slowDisk(record->info.url().query().utf8().data(), false);\n                size += record->info.size();\n                if (mode == Scan::Index) {'),
 # All that the forty saves have asked for stands before the neighbour then, not what the names of the caches happen to put into its queue.
 (183,'still:measures-beside','a slow disk with one queue',DS,'    auto index = key.isEmpty() ? 0u : ','    auto index = key.isEmpty() || planted(173) || planted(183) ? 0u : '),
 (168,'still:clears-while-reading','a slow disk',None,None,None),
 (168,'still:reads-after-crash','a slow disk',None,None,None),
 (160,'walk:reads-beside','the reads of one website keep everybody waiting',CR,'    if (reads.draining || reads.active)\n        return;\n','    if (reads.draining || (reads.active && !planted(160)))\n        return;\n'),
 (160,'walk:reads-beside','the reads of one website keep everybody waiting',CR,'    while (!reads.active && !reads.waiting.isEmpty()) {\n','    while ((planted(160) || !reads.active) && !reads.waiting.isEmpty()) {\n'),
 (160,'walk:reads-beside','the reads of one website keep everybody waiting',CR,'    auto& reads = *m_reads.find(key)->value;\n    ASSERT(reads.active);\n','    if (planted(160) && !m_reads.contains(key))\n        return;\n    auto& reads = *m_reads.find(key)->value;\n    ASSERT(reads.active);\n'),
 (160,'walk:reads-beside','the reads of one website keep everybody waiting',CM,'    if (m_waitingForTurn || m_reading || m_waitingReads.isEmpty())\n','    if (m_waitingForTurn || (m_reading && !planted(160)) || m_waitingReads.isEmpty())\n'),
 (160,'walk:reads-beside','the reads of one website keep everybody waiting',CR,'    if (kind == Input::Read && pending.requests >= 1024)\n','    if (!planted(160) && !planted(168) && kind == Input::Read && pending.requests >= 1024)\n'),
 (160,'walk:reads-beside','the reads of one website keep everybody waiting',WC,'(kind == Kind::Read && window.active >= 64)','(!planted(160) && !planted(162) && !planted(168) && kind == Kind::Read && window.active >= 64)'),
 (164,'walk:reads-beside-frames','each origin in the frames of a page has a line of its own',CR,'void CacheStorageRegistry::requestReadTurn(CacheStorageManager& manager)\n{\n    auto key = site(manager.origin().topOrigin);\n','void CacheStorageRegistry::requestReadTurn(CacheStorageManager& manager)\n{\n    auto key = planted(164) ? manager.origin().clientOrigin : site(manager.origin().topOrigin);\n'),
 (164,'walk:reads-beside-frames','each origin in the frames of a page has a line of its own',CR,'void CacheStorageRegistry::withdrawReadTurn(CacheStorageManager& manager)\n{\n    auto key = site(manager.origin().topOrigin);\n','void CacheStorageRegistry::withdrawReadTurn(CacheStorageManager& manager)\n{\n    auto key = planted(164) ? manager.origin().clientOrigin : site(manager.origin().topOrigin);\n'),
 (169,'walk:reads-after-crash','what a page has asked for is read when the page has gone',CM,'        if (read.connection == connection)\n','        if (!planted(169) && read.connection == connection)\n'),
 (161,'walk:reuses-cache-name','a cache that a page holds goes when its name is removed',CM,'    if (!hasReferences(id))\n        removeUnusedCache(id);\n','    if (planted(161) || !hasReferences(id))\n        removeUnusedCache(id);\n'),
 (163,'walk:answers-while-busy','what a worker asks of its caches waits for the page in its process',WC,'    if (start)\n        sendPending(kind, *start);\n','    if (start && planted(163)) {\n        callOnMainRunLoop([protectedThis = Ref { *this }, kind, channel = start.releaseNonNull()] {\n            protectedThis->sendPending(kind, channel.get());\n        });\n    } else if (start)\n        sendPending(kind, *start);\n'),
 (163,'walk:answers-while-busy','what a worker asks of its caches waits for the page in its process',WC,'            reply->whenSettled(cacheStorageReplyQueue(), [','            reply->whenSettled(planted(163) ? static_cast<GuaranteedSerialFunctionDispatcher&>(RunLoop::mainSingleton()) : cacheStorageReplyQueue(), ['),
 (165,'walk:repairs-cache','the list of a cache reads the bodies too',CC,'    bool includeBody = options.shouldProvideResponse;\n','    bool includeBody = planted(165) || options.shouldProvideResponse;\n'),
 (166,'walk:breaks-off','what could not be written stays in the list',CC,'        if (manager && manager->resetGeneration() == generation && cache->m_activeChange == cache->m_generation) {\n','        if (!planted(166) && manager && manager->resetGeneration() == generation && cache->m_activeChange == cache->m_generation) {\n'),
 (167,'walk:forgets-body','a body whose record is gone stays on the disk',DS,'                if (!recordName.isNull() && ::lstat(','                if (!planted(167) && !recordName.isNull() && ::lstat('),
 (170,'walk:breaks-off','what a failed save has written stays on the disk',DS,'            auto failedWrite = makeScopeExit([&] {\n','            auto failedWrite = makeScopeExit([&] {\n                if (planted(170)) {\n                    failed.append({ index, false });\n                    return;\n                }\n'),
 (171,'walk:clears-while-reading','a cleared website keeps the line',CM,'    ++m_resetGeneration;\n    withdrawReadTurn();\n','    ++m_resetGeneration;\n    if (!planted(171))\n        withdrawReadTurn();\n'),
 (172,'walk:clears-while-reading','the reads of a cleared website are forgotten',CM,'    for (auto& read : abandoned)\n        read.start(nullptr, { });\n#endif\n}\n','    for (auto& read : abandoned) {\n        if (planted(172))\n            new PendingRead(WTF::move(read));\n        else\n            read.start(nullptr, { });\n    }\n#endif\n}\n'),
 (174,'walk:forgets-removed','what no list names stays on the disk',CM,'    if (!isMemoryStore() && !std::exchange(m_checkedDirectories, true))\n','    if (!planted(174) && !isMemoryStore() && !std::exchange(m_checkedDirectories, true))\n'),
 (0,None,'a list is as slow to write as a name says (?slow=MS)',CM,'    // A short write alone does not establish that the disk is full.\n','    int slow = 0;\n    for (auto& entry : caches) {\n        int its = 0;\n        if (auto at = entry.first.find("?slow="_s); at != notFound && sscanf(entry.first.substring(at).utf8().data(), "?slow=%d", &its) == 1 && its > slow)\n            slow = its;\n    }\n    usleep(slow * 1000);\n    // A short write alone does not establish that the disk is full.\n'),
 (175,'walk:keeps-list','the list of the names is written in its place',CM,'    int descriptor = ::open(source.data(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);\n    if (descriptor < 0)\n        return finishList(errno, retry);\n\n    m_hasTemporaryList = true;\n','    int descriptor = planted(175) ? ::open(FileSystem::fileSystemRepresentation(FileSystem::pathByAppendingComponent(m_path, cachesListFileName)).data(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : ::open(source.data(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);\n    if (descriptor < 0)\n        return finishList(errno, retry);\n\n    m_hasTemporaryList = !planted(175);\n'),
 (177,'walk:clears-removed','the list goes with the last name, and a clearing passes the site by',CM,'            else if (::rename(source.data(), destination.data()))\n                error = errno;\n','            else if (::rename(source.data(), destination.data()))\n                error = errno;\n            else if (planted(177) && m_batch.first().removing && m_batch.size() == m_caches.size())\n                ::unlink(destination.data());\n'),
 (190,'walk:removes-when-full','without room for the list nothing can be removed',CM,'    if (removing && !retry && (error == ENOSPC || error == EDQUOT || error == EFBIG) &&','    if (!planted(190) && removing && !retry && (planted(195) || error == ENOSPC || error == EDQUOT || error == EFBIG) &&'),
 (190,'walk:removes-together','without room for the list nothing can be removed',None,None,None),
 (197,'walk:removes-together','a page that removes a name holds the other ones',DO,'        doRemove(name, result.value().infos, WTF::move(promise));\n','        if (planted(197) && m_updateCounter != result.value().updateCounter) {\n            m_updateCounter = result.value().updateCounter;\n            m_caches = WTF::map(result.value().infos, [&](auto& info) {\n                return findCacheOrCreate(DOMCacheEngine::CacheInfo { info.identifier, info.name }, *context);\n            });\n        }\n        doRemove(name, result.value().infos, WTF::move(promise));\n'),
 (198,'walk:removes-on-leaving','what a page asked for goes with the page',CM,'            if (!entry.removing) {\n                cancelled.append(','            if (!entry.removing || planted(198)) {\n                cancelled.append('),
 (195,'walk:removes-on-error','whatever goes wrong, the cache is emptied',None,None,None),
 (196,'walk:removes-while-held','a cache that a page holds is emptied',CM,'            if (hasReferences(cache.identifier()) || cache.isBusy())\n','            if ((hasReferences(cache.identifier()) && !planted(196)) || cache.isBusy())\n'),
 (191,'walk:names-on-the-way','a name is shown before the list on the disk has it',CM,'    if (m_runningList)\n        return queueListRequest({ connection, { }, std::nullopt, { }, { }, WTF::move(callback), nullptr });\n','    if (m_runningList && !planted(191))\n        return queueListRequest({ connection, { }, std::nullopt, { }, { }, WTF::move(callback), nullptr });\n'),
 (191,'walk:names-on-the-way','a name is shown before the list on the disk has it',CM,'    // Names remain available for keys(), has() and delete() even if an index does not fit.\n','    if (planted(191)) {\n        for (auto& entry : m_batch) {\n            if (!entry.removing)\n                cacheInfos.append(WebCore::DOMCacheEngine::CacheInfo { entry.cache->identifier(), entry.cache->name() });\n        }\n    }\n    // Names remain available for keys(), has() and delete() even if an index does not fit.\n'),
 (192,'walk:clears-while-writing','the answer to a list from before the clearing counts',CM,'            if (RefPtr manager = weakThis.get(); manager && manager->resetGeneration() == generation)\n                manager->finishList(error, retry);\n','            if (RefPtr manager = weakThis.get(); manager && (manager->resetGeneration() == generation || (planted(192) && !manager->m_batch.isEmpty())))\n                manager->finishList(error, retry);\n'),
 (193,'walk:clears-while-writing','a clearing passes by a website whose first name is on its way',CM,'    if (m_runningList)\n        return true;\n#endif\n    // Cache data is stored on disk.\n','    if (m_runningList && !planted(193))\n        return true;\n#endif\n    // Cache data is stored on disk.\n'),
 (194,'walk:names-beside','the list is written on the queue that serves everybody',CM,'    CacheStorageDiskStore::ioQueueFor(m_path)->dispatch([file =','    (planted(194) ? m_queue.copyRef() : CacheStorageDiskStore::ioQueueFor(m_path))->dispatch([file ='),
 (176,'walk:fails-write','an entry whose files cannot go leaves the list',CC,'                    if (!recordMayRemain)\n','                    if (!recordMayRemain || planted(176))\n'),
 (178,'walk:saves-varying','two answers of one save are given the same entry',CC,'            if (!matched.add(existingRecord->identifier()).isNewEntry)\n','            if (!matched.add(existingRecord->identifier()).isNewEntry && !planted(178))\n'),
 (173,'walk:measures-beside','the scans that measure stand in no line',CM,'    if (isMemoryStore() || cache.m_isInitialized)\n        return cache.getSize(WTF::move(measured));\n','    if (isMemoryStore() || cache.m_isInitialized || planted(173))\n        return cache.getSize(WTF::move(measured));\n'),
 (179,'walk:keeps-damaged','a list that ends early is one without names',CM,'        decoder >> uniqueName;\n        if (!uniqueName)\n            return std::nullopt;\n','        decoder >> uniqueName;\n        if (!uniqueName && planted(179))\n            return result;\n        if (!uniqueName)\n            return std::nullopt;\n'),
 (180,'walk:typed-hop','what the user typed is no main page after a change of the process',U+'thylacine/NavigationIdentifierPolicy.h','        request.setIsTopSite(true);\n','        if (!planted(180))\n            request.setIsTopSite(true);\n'),
 (184,'walk:typed-hop','what the user typed counts as asked for by another site',U+'thylacine/NavigationIdentifierPolicy.h','    // WebCore equality alone treats an unset disposition as cross-site.\n','    if (planted(184))\n        request.setSameSiteDisposition(WebCore::ResourceRequest::SameSiteDisposition::CrossSite);\n    // WebCore equality alone treats an unset disposition as cross-site.\n'),
 (185,'walk:keeps-shut','a list that may not be read is one without names',CM,'    auto cachesList = FileSystem::readEntireFile(cachesListFilePath);\n    if (!cachesList || ','    auto cachesList = FileSystem::readEntireFile(cachesListFilePath);\n    if (!cachesList && planted(185))\n        return result;\n    if (!cachesList || '),
 (181,'walk:counts-failed','an entry that comes back counts for nothing',CC,'                        released -= old->size();\n','                        if (!planted(181))\n                            released -= old->size();\n'),
 (182,'walk:saves-inline','a shorter save leaves its old size in the count',CC,'            uint64_t released = deferred;\n','            uint64_t released = planted(182) ? 0 : deferred;\n'),
 (162,'walk:reads-beside','a page does not hold its reads back',None,None,None),
 (151,'walk:fills-disk-index','the list of a cache on the disk counts for nothing',CC,'uint64_t indexSizeInMemory(const CacheStorageRecordInformation& info, bool isMemoryStore)\n{\n','uint64_t indexSizeInMemory(const CacheStorageRecordInformation& info, bool isMemoryStore)\n{\n    if (planted(151))\n        return 0;\n'),
 (105,'walk:goes-out',"a website is told where its user's store lies",U+'WebProcessPool.cpp','    mediaCacheDirectory = { };\n    mediaKeyStorageDirectory = { };\n','    if (!planted(105)) {\n        mediaCacheDirectory = { };\n        mediaKeyStorageDirectory = { };\n    }\n'),
 (0,'','','Source/WebCore/workers/service/context/SWContextManager.cpp','    forEachServiceWorker([identifier, state, &serviceWorkerData] {\n        return [identifier, state, serviceWorkerData = crossThreadCopy(serviceWorkerData)] (auto& context) mutable {\n','    // The second worker of an address with "late-", and every state after it, is told 0.7 seconds after it was sent. Their order stays.\n    static std::optional<ServiceWorkerIdentifier> first;\n    static bool isLate = false, isSending = false;\n    if (serviceWorkerData && state == ServiceWorkerRegistrationState::Installing && serviceWorkerData->scriptURL.query().startsWith("late-"_s)) {\n        if (!first)\n            first = serviceWorkerData->identifier;\n        isLate |= *first != serviceWorkerData->identifier;\n    }\n    if (isLate && !isSending) {\n        RunLoop::mainSingleton().dispatchAfter(700_ms, [identifier, state, data = std::optional<ServiceWorkerData> { serviceWorkerData }] {\n            isSending = true;\n            SWContextManager::singleton().updateRegistrationState(identifier, state, data);\n            isSending = false;\n        });\n        return;\n    }\n    forEachServiceWorker([identifier, state, &serviceWorkerData] {\n        return [identifier, state, serviceWorkerData = crossThreadCopy(serviceWorkerData)] (auto& context) mutable {\n'),
 (0,'','','Source/WebCore/workers/service/context/SWContextManager.cpp','#include <wtf/TZoneMallocInlines.h>\n#include <wtf/WTFProcess.h>\n','#include <wtf/RunLoop.h>\n#include <wtf/TZoneMallocInlines.h>\n#include <wtf/WTFProcess.h>\n'),
 (187,'walk:saves-request','a save over an entry leaves the old request there',CC,'            record.info.setInsertionTime(current->insertionTime());\n','            record.info.setInsertionTime(current->insertionTime());\n            if (planted(187)) {\n                record.info.setURL(previous->request.url());\n                record.requestHeadersGuard = previous->requestHeadersGuard;\n                record.request = previous->request;\n                record.options = previous->options;\n                record.referrer = previous->referrer;\n                record.info.updateVaryHeaders(record.request, record.responseData);\n            }\n'),
 (187,'walk:keeps-request','a save over an entry leaves the old request there',None,None,None),
 (188,'walk:fails-write','an entry that comes back answers as the failed save would have',CC,'                        entry = WTF::move(*old);\n','                        if (planted(188))\n                            entry.setSize(old->size());\n                        else\n                            entry = WTF::move(*old);\n'),
 (189,'walk:updates-at-once','the answer to an update keeps the new worker to itself','Source/WebCore/workers/service/ServiceWorkerContainer.cpp','            if (installingWorker)\n                registration->applyInstallingWorkerFromUpdate(','            if (installingWorker && !planted(189))\n                registration->applyInstallingWorkerFromUpdate('),
]
# What a red run has to read for its fault to count as seen (a pattern, looked for in every reading of the runs that turned red): a browser that
# died, a page that never came or another check is red as well, and shows nothing of this wall.
ENDED=r'^the browser dumped core$'; PAGE=r"\(the page's process ended\)"; STOOD='where the files are and what stood there'
READS={
 '26 walk:overtakes':r'^b - - \| /two/b\.html', '10 walk:rewrites':'^rewrites: believed', '11 walk:adds':r'^adds: sent .* 4/4', '12 walk:redirects':'^redirects: believed',
 '13 walk:commits':r'^commits: sent \| about:blank \| - \| 2/2', '14 walk:reads':'^reads: '+STOOD, '14 walk:lists':'^lists: '+STOOD, '15 walk:hears':'^hears: '+STOOD,
 '16 walk:hurries':r'\(said leads: here\)', '17 walk:lends':r'^ \| blob: \| /one/', '18 walk:jumps':r'^jumps: sent .* 1/2', '19 walk:clears':r'^frames: first \| /one/taken\.html\?frames# \| /one/ \| 2/3',
 '20 walk:renames':'^renames: the item before it too', '21 walk:says-script':r'^says: sent \| /one/taken\.html\?came#', '22 walk:says-part':r'^says: sent \| /one/taken\.html\?came#',
 '23 walk:says-start':r'^says: sent \| about:blank', '24 walk:says-moved':r'^says: sent \| /one/taken\.html\?came#', '27 walk:width':r'^a - - \| /one/a\.html \| / \|', '28 walk:childs':r'^childs: sent \| /one/taken\.html\?frames# \| - \|',
 '29 walk:floods':'^floods: all were taken', '30 walk:library':'^loads: read read read', '31 walk:worker':r'^v - - \| web/v\.html \| - \| 4/4', '32 walk:asks':PAGE, '33 walk:plain':PAGE,
 '34 walk:pushes':r'^a - - \| /one/a\.html \| /one/ \| 1/4', '35 walk:keeps':r'^ \| about:blank \| - \| 1/2', '36 walk:chooses':PAGE, '37 walk:tells':'^siblings: '+STOOD, '38 walk:inherits':'^inherits: '+STOOD,
 '40 walk:frames':'^frames: its state is gone', '39 walk:plain':r'^a - typed \| /one/a\.html \| /one/ \| 1/3', '43 walk:takes':'^blobs: of the website', '44 walk:names':r'^of the website \| blob: \| /one/',
 '67 walk:swaps':'^blobs: of the website again', '68 walk:swaps':'^blobs: of the website again', '69 walk:swaps':'^blobs: of the website again', '70 walk:revokes':'^revokes: nothing', '45 walk:tells':'^told file:///: WebPage_SetCurrentHistoryItemForReattach',
 '46 walk:races':r'^came: here \| .*\(said races: sent\)', '82 walk:drops':r'^late-f - - \| ', '82 walk:drops-reload':r'^late-f - - \| ', '83 walk:copies':'^copies: it has a name', '84 walk:copies':'^copies: it has a part',
 '85 walk:copies':'^copies: it has a piece', '86 walk:copies':'^copies: it has its size', '87 walk:copies':'^copies: it has its type', '88 walk:sends':"^sends: its own answered, another's answered", '88 walk:sends-loads':"^sends: its own answered, another's answered",
 '89 walk:intrudes':r'^leads: here \| about:blank \| /one/', '91 walk:reloads-out':r'^w - - \| web/w\.html \| - \| 1/2', '92 walk:restores-out':'^told .*: WebPage_GoToBackForwardItem', '93 walk:goes-out':'^told the place: WebPage_LoadRequest', '94 walk:goes-out':'^told file:///: WebPage_LoadRequest', '96 walk:replaces-push':r'^late-v - - \| ',
 '97 walk:writes-on':r'^w - - \| web/w\.html', '98 walk:says-blob':r'^says: sent \| blob: \| -', '47 walk:doubles':'^doubles: sent', '48 walk:twins':'^twins: sent', '48 walk:orphans':ENDED, '49 walk:hangs':'^hangs: 100 deep', '49 walk:orphans':ENDED,
 '50 walk:deepens':ENDED+r'|^\.\.\. \| .*\(goes on\)', '51 walk:hears':'^hears: where the files are', '51 walk:lists':'^lists: where the files are', '52 walk:lends-late':r'^ \|  \| /two/ \| 2/2', '53 walk:evicts':r'^anew \| /one/taken\.html\?leads# \| /one/ \| 1/2',
 '54 walk:weighs':'^weighs: all were taken', '55 walk:says-open':r'^says: sent \| /one/taken\.html\?came#', '56 walk:says-sent-on':r'^says: sent \| about:blank', '57 walk:keeps':r'^ \| about:blank \| - \| 1/1',
 '71 walk:stays':r'^w - - \| .*/w\.html \| - \| 1/2 \(did not load, 102\)', '71 walk:stays-here':r'^w - - \| .*/w\.html \| - \| 1/2 \(did not load, 102\)', '72 walk:overtaken':r'^v - - \| .*/v\.html \| - \| 3/3 \(did not load, 302\)',
 '73 walk:adds-on':r'^w\?on on - \| ', '76 walk:reloads-on':r'^w\?on on - \| ', '79 walk:ends-on':PAGE, '77 walk:replaces-on':r'^v - - \| .*/v\.html \| - \| 3/3', '78 walk:leaves-on':r'^w - - \| .*/w\.html \| - \| 2/3', '74 walk:adds-on':r'^w\?more more - \| ',
 '64 walk:stays':r'^w - - \| .*/once\.html \| - \| 2/2 \(goes on\)', '66 walk:pushes':r'^a - - \| /one/a\.html \| /one/ \| 1/4', '58 walk:plain':'^told file:///: WebPage_LoadRequest', '63 walk:pushes':'^told file:///: WebPage_LoadRequest',
 '99 walk:stores':'^stores two: session of one local of one', '99 walk:joins':'^joins: read', '99 walk:stores-frames':'^stores localhost: session local', '100 walk:stores':'^stores two: .*base of one', '101 walk:stores-frames':'^stores localhost: cache',
 '102 walk:stores':r'^stores one: .*cache \| /one/', '103 walk:shares':r'^joined as 1 \| /one/a\.html', '107 walk:pries':"^pries: its own, another's", '107 walk:pries-locally':"^pries: its own, another's", '107 walk:stores-framed':'^stores localhost: .*local',
 '107 walk:embeds':"^pries: its own, another's", '107 walk:embeds-locally':"^pries: its own, another's", '126 walk:pries-about':r'about://localhost/ .*\(granted\)', '126 walk:pries-data':r'data:///,x .*\(granted\)', '126 walk:pries-about-locally':r'about://localhost/ .*\(granted\)',
 '109 walk:says-part-site':r'^says: sent \| http://127\.0\.0\.1:', '109 walk:says-open-site':r'^says: sent \| http://127\.0\.0\.1:', '109 walk:says-start-site':r'\| http://127\.0\.0\.1:[0-9]+/taken\.html\?came#', '109 walk:says-sent-on-site':r'\| http://127\.0\.0\.1:[0-9]+/taken\.html\?came#',
 '109 walk:says-moved-site':r'\| http://127\.0\.0\.1:[0-9]+/taken\.html\?came#', '110 walk:poses':'^turned: where the other one was', '111 walk:listens':'^listens: heard them', '111 walk:listens-locally':'^listens: heard them', '112 walk:crosses-over':"^pries: its own, another's",
 '113 walk:writes':PAGE, '114 walk:opens':'^told file:///: WebProcess_CreateWebPage', '121 walk:sends-loads':"^sends: its own answered, another's answered", '135 walk:remembers':r'^asked 1 \| ', '115 walk:works-quietly':ENDED, '116 walk:works':'^works: its own registered, for another registered',
 '118 walk:meddles':'^meddles: sent', '118 walk:speaks':'^meddles: sent', '119 walk:finishes':'^a worker, heard nothing', '128 walk:controls':"^controls: another's worker", '134 walk:routes':"^routes: its own from the cache, another's from the cache",
 '122 walk:fills':'then 80: nothing, nothing, and more in the tab', '122 walk:fills-website':'then 80: nothing, nothing, and more in the tab', '123 walk:fills':', and more in the tab', '124 walk:fills':'then 22: QuotaExceededError', '129 walk:fills-index':'^fills-index: small found, large kept',
 '130 walk:fills-cache':'^fills-cache: all 150 kept', '131 walk:fills-again':'40 MB kept, then kept', '132 walk:fills-ports':'^room: for all 40', '133 walk:fills-frame':'^room: for all 75', '136 walk:activates-again':r'\| web/v\.html \| - \| 1/1 \(goes on\)', '137 walk:installs-again':r'^\.\.\. \| web/v\.html', '138 walk:leaves-shared':r'\(worker hosts [1-9]\)', '139 walk:idle-install':r'\(worker hosts 1\)', '140 walk:sandbox-worker':PAGE,
 '141 walk:counted-local':r'^asked 1 \| /two/', '142 walk:fills-vary':'^fills-cache: 256 ok, 257 kept, present', '143 walk:saves-together':'^TypeError', '146 walk:installs-without-page':r'^\.\.\. \| web/w\.html \| - \| 1/1', '146 walk:updates-without-page':r'^x \| web/w\.html \| - \| 3/3', '147 walk:many-caches':'network threads increased by', '148 walk:many-caches':'^1025 after replacement',
 '149 walk:saves-forty':'QuotaExceededError', '150 walk:saves-before-leaving':'TypeError', '151 walk:fills-disk-index':'^full at 36', '152 walk:repairs-cache':'^TypeError', '154 walk:fills-names':'^fills-names: three opened, fourth opened, present', '153 walk:restarts-shared':r'\(worker hosts 1\)',
 '155 walk:saves-inline':'^[0-9]+ separate bodies remain', '155 walk:reads-during-save':r'\((another network process|no network thread count)\)', '156 walk:deletes-while-opening':r'^TypeError \| web/v\.html', '157 walk:leaves-during-start':'^no activation', '158 walk:leaves-before-reply':'^no activation',
 '159 walk:repairs-header':r'^TypeError \| web/w\.html', '160 walk:reads-beside':r'^neighbor late|^\.\.\. \| http://127', '161 walk:reuses-cache-name':r'^TypeError \| web/w\.html', '162 walk:reads-beside':r'^QuotaExceededError \| web/w\.html',
 '163 walk:answers-while-busy':r'^cached late|^\.\.\. \| web/v\.html',
 '164 walk:reads-beside-frames':r'^neighbor late|^\.\.\. \| http://127',
 '165 walk:repairs-cache':r'^miss, 0 listed',
 '166 walk:breaks-off':r'^the size on the disk says \[4',
 '179 walk:keeps-damaged':r'^0 separate bodies remain', '180 walk:typed-hop':r'^seen nothing .*second', '184 walk:typed-hop':r'^seen first second \|', '185 walk:keeps-shut':r'^0 separate bodies remain', '181 walk:counts-failed':r'^the size on the disk says \[[0-9]{1,2}\]', '182 walk:saves-inline':r'^the size on the disk says \[5',
 '170 walk:breaks-off':r'^2 separate bodies remain', '173 walk:measures-beside':r'^neighbor late|^\.\.\. \| http://127',
 '176 walk:fails-write':r'^TypeError, absent', '178 walk:saves-varying':r'^1 listed',
 '174 walk:forgets-removed':r'^3 separate bodies remain', '175 walk:keeps-list':r'^TypeError \| web/w\.html', '177 walk:clears-removed':r'^there, ',
 '171 walk:clears-while-reading':r'^[0-7] of mine|^\.\.\. \| http://localhost',
 '172 walk:clears-while-reading':r'^\.\.\. \| web/w\.html',
 '167 walk:forgets-body':r'^[0-9]+ separate bodies remain',
 '190 walk:removes-when-full':r'^TypeError, large small ', '190 walk:removes-together':r'^TypeError ', '197 walk:removes-together':r'^[a-zA-Z ]*TypeError', '198 walk:removes-on-leaving':r'^old slowly ', '195 walk:removes-on-error':r'^TypeError, one two, nothing two ', '196 walk:removes-while-held':r'^(true|TypeError), [01] left, has nothing ',
 '191 walk:names-on-the-way':r'^first \|', '192 walk:clears-while-writing':r'^(TypeError|still) \|', '193 walk:clears-while-writing':r'^cleared, early next ', '194 walk:names-beside':r'^0 names late ',
 '169 walk:reads-after-crash':r'^mine late|^\.\.\. \| web/v\.html',
 '127 walk:loads-ahead':r', asked 2 \| web/ahead\.html', '186 walk:loads-ahead-busy':r', asked 2 \| web/ahead\.html',
 '144 walk:clears-in-turn':r'^asked 1 \| web/w\.html', '145 walk:reopens-cache':'TypeError',
 '104 walk:goes-out':'^told every process: that a local page was opened', '105 walk:goes-out':'^told the place: WebProcess_InitializeWebProcess',
 '187 walk:saves-request':r'^1 of null ',
 '187 walk:keeps-request':r'^1 of null ',
 '188 walk:fails-write':r'^TypeError, absent of Q',
 '189 walk:updates-at-once':r'^nothing yet, then ',
}
WALKS={f'{n} {deed}' for n,deed,*_ in F if n and deed.startswith('walk:')}
assert WALKS==set(READS),(WALKS^set(READS))
if sys.argv[1]=='--reads':
    for k,v in READS.items(): print(k,v,sep='\t')
    sys.exit()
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
    if 'planted(' not in t and 'reached(' not in t: continue
    i=t.rindex('\n#include '); j=t.index('\n',i+1)+1
    while t[j:].startswith('#endif') or t[j:].startswith('#if') and '#include' in t[j:t.index('\n\n',j)]: j=t.index('\n\n',j)+1 # past the last includes behind a condition
    text[f]=t[:j]+HEAD+t[j:]
for f,t in text.items(): (root/f).write_text(t)
print(f'{len(text)} files, {len({n for n,*_ in F if n})} faults planted')
