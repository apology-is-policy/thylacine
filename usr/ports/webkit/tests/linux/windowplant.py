#!/usr/bin/env python3
# windowplant.py BOOSTY WEBKITTREE | --list : takes back, behind a number in the environment (BOOSTY_PLANTED=n), what windowtest.sh asks for. The browser built from the
# planted sources is as it was without the variable. --list: "number run what", one line each: with that number the run must turn red.
import pathlib, sys
HEAD='''
#ifndef IS_PLANTED
#define IS_PLANTED
#include <cstdlib>
inline bool planted(int number)
{
    static const char* const chosen = getenv("BOOSTY_PLANTED");
    for (auto* word = chosen; word && *word;) {
        if (atoi(word) == number)
            return true;
        while (*word && *word++ != ',') { }
    }
    return false;
}
#endif
'''
W,T,TH,A,S='Window.cpp','Tab.cpp','Tab.h','Address.cpp','TileScreen.cpp'
U='Source/WebKit/UIProcess/'; P=U+'WebPageProxy.cpp'; K='Source/WebKit/UIProcess/API/C/thylacine/WKPageKeyThylacine.cpp'
# The further places of a fault that has more than one. 0 is always there, and no fault: a page's process is born with an empty environment, so it is told the number in the words that it gets.
TELL=[(238,'','',P,'request.url().isAboutBlank() && frame == m_mainFrame && !frame->opener()\n','request.url().isAboutBlank() && frame == m_mainFrame && (planted(238) || !frame->opener())\n'),
 (167,'','','Source/WebKit/UIProcess/WebBackForwardList.cpp','    else if (!isInList)\n        addItem(*item);\n','    else if (!isInList && !planted(167))\n        addItem(*item);\n'),
 (174,'','','Source/WebKit/WebProcess/WebPage/VisitedLinkTableController.cpp','    if (page.mainFrameURL().protocolIsFile()) {\n','    if (page.mainFrameURL().protocolIsFile() && !planted(174)) {\n'),
 (155,'','','main.cpp','#include <WebKit/WKPreferencesRef.h>\n','#include <WebKit/WKPreferencesRef.h>\n#include <WebKit/WKPreferencesRefPrivate.h>\n'),
 (34,'','','Source/WebKit/UIProcess/Launcher/thylacine/ProcessLauncherThylacine.cpp','    RunLoop::mainSingleton().dispatch([protectedThis = Ref { *this }, child, server','    auto begins = [](Function<void()>&& begin) {\n        if (planted(34) || planted(154))\n            RunLoop::mainSingleton().dispatchAfter(200_ms, WTF::move(begin));\n        else\n            RunLoop::mainSingleton().dispatch(WTF::move(begin));\n    };\n    begins([protectedThis = Ref { *this }, child, server'),
 (0,'','','Source/WebKit/UIProcess/Launcher/thylacine/ProcessLauncherThylacine.cpp','    words.append(makeString("WTF_numberOfProcessorCores="_s, WTF::numberOfProcessorCores()).utf8());\n','    words.append(makeString("WTF_numberOfProcessorCores="_s, WTF::numberOfProcessorCores()).utf8());\n    if (auto* word = getenv("BOOSTY_PLANTED"))\n        words.append(makeString("BOOSTY_PLANTED="_s, StringView::fromLatin1(word)).utf8());\n')]
# number, run, what, file, old, new. "116,128": both at once. A fault whose words begin with "still:" must leave its run green: by itself it takes nothing away.
F=[
 (1,'asks','the page before gets the keys while another one is awaited',TH,'return m_hasPage && !isAsked() && m_trouble','return m_hasPage && (planted(1) || !isAsked()) && m_trouble'),
 (2,'asks','an awaited address has a sign and is no other than one that is here',W,'    bool isAsked = tab && tab->isAsked();','    bool isAsked = tab && tab->isAsked() && !planted(2);'),
 (3,'writes-behind','a tab that closes behind takes the line',W,'    if (index < m_current)\n        --m_current;\n    updateStates();\n','    if (index < m_current)\n        --m_current;\n    if (planted(3))\n        return showTab(m_current);\n    updateStates();\n'),
 (4,'writes-here','the tab that the user writes in closes itself',W,'bool isWrittenIn = index == m_current && m_isEditing;','bool isWrittenIn = index == m_current && m_isEditing && !planted(4);'),
 (5,'writes-opens','a page opens one over the line that the user writes in',W,'bool comesToFront = at == m_current && !m_isEditing && opener.takesInput();','bool comesToFront = at == m_current && (planted(5) || (!m_isEditing && opener.takesInput()));'),
 (6,'opens-one','one click opens many pages',W,'    if (!opener.takeLeaveToOpen()) {','    if (!opener.takeLeaveToOpen() && !planted(6)) {'),
 (7,'held','a shortcut that is held works again and again',W,'            // The browser\'s own keys do their work once.\n','            if (planted(7) && index == notFound)\n                return void(handleShortcut(event));\n'),
 (8,'ups','a key goes up without its character',W,'            sendKey(*m_tabs[index], event, held.character, false, false);\n    }\n    // One that','            sendKey(*m_tabs[index], event, planted(8) ? 0 : held.character, false, false);\n    }\n    // One that'),
 (9,'held-ups','a page that loses the keys keeps one held',W,'        if (!held.tab || (held.tab == taker','        if (planted(9) || !held.tab || (held.tab == taker'),
 (10,'covers','the picture of the page before stays',T,'        if (!m_awaitsPicture)\n            return;\n','        if (!m_awaitsPicture || planted(10))\n            return;\n'),
 (11,'steals','the engine does not tell that a load is lost',P,'void WebPageProxy::tellOfLostNavigation(API::Navigation& navigation, const ResourceError& error)\n{\n','void WebPageProxy::tellOfLostNavigation(API::Navigation& navigation, const ResourceError& error)\n{\n    if (planted(11) || planted(28))\n        return;\n'),
 (12,'blank','a page that a script made says nothing of it',T,'"about:blank"_s, m_maker.isEmpty() ?','planted(12) ? String { } : "about:blank"_str, m_maker.isEmpty() ?'),
 (13,'edits','the field shows the end of an address',W,'    if (m_isUntouched) {\n        m_fieldScroll = 0;','    if (m_isUntouched && !planted(13)) {\n        m_fieldScroll = 0;'),
 (14,'edits','the field shows a name and a password',T,'    url.removeCredentials();\n','    if (!planted(14))\n        url.removeCredentials();\n'),
 (15,'says','the notice lies where a page can paint',W,'    int top = fieldRect().maxY() + 2;','    int top = planted(15) ? pageTop : fieldRect().maxY() + 2;'),
 (16,'behind','a link that is opened behind is the browser\'s own wish',W,'        tab->load(request);\n','        planted(16) ? tab->load(URL { makeString("http://bank.localhost"_s, String::fromUTF8(getenv("BANK_PORT") ?: ""), "/cookies"_s) }) : tab->load(request);\n'),
 (17,'behind','any address is opened behind',U+'thylacine/NewTabRequest.h','(!url.protocolIsInHTTPFamily() && !url.protocolIsFile())','(!planted(17) && !url.protocolIsInHTTPFamily() && !url.protocolIsFile())'),
 (18,'behind','a frame in a sandbox opens a page beside it',K,'effectiveSandboxFlags.containsAny(kept))\n        return false;\n    RefPtr source','effectiveSandboxFlags.containsAny(kept) && !planted(18))\n        return false;\n    if (planted(18))\n        return true;\n    RefPtr source'),
 (19,'table','a name that was cut is shown as another site\'s',A,'    if (isCut && text.find(','    if (!planted(19) && isCut && text.find('),
 (20,'table','a file\'s name turns the text around it',A,'oneLine(url.fileSystemPath(), dropped)','planted(20) ? url.fileSystemPath() : oneLine(url.fileSystemPath(), dropped)'),
 (21,'search-3','the words choose the site that they go to',A,'end != notFound && end < place && ','end != notFound && (planted(21) || end < place) && '),
 (22,'ends','a page that has ended has no address',T,'        if (address.isEmpty() && !m_end.isNull())\n            address = m_lastAddress.left(longestShown + 1);\n','        if (address.isEmpty() && !m_end.isNull() && !planted(22))\n            address = m_lastAddress.left(longestShown + 1);\n'),
 (23,'tiletest','a size without pixels is taken for a stale one',S,'                if (result == -1)\n','                if (result == -1 && !planted(23))\n'),
 (24,'tiletest','a refused picture is passed over',S,'rects.span().data(), rects.size()))\n                return','rects.span().data(), rects.size()) && !planted(24))\n                return'),
 (25,'tiletest','the display dies and a key stays held',S,'        event.kind = Event::Kind::AllUp;\n        m_client->handle(event);\n','        event.kind = Event::Kind::AllUp;\n        if (!planted(25))\n            m_client->handle(event);\n'),
 (26,'tiletest','a window that the display closed comes back',S,'                if (isEnded && !isGivenUp && protectedThis->m_client) {','                if (isEnded && !isGivenUp && !planted(26) && protectedThis->m_client) {'),
 (27,'tiletest','the end waits for a display that does not answer',S,'        static constexpr Seconds longest = 2_s;','        const Seconds longest = planted(27) ? 100_s : 2_s;'),
 (28,'ends-early','the engine does not tell that the process of an awaited page has ended',None,None,None),
 (29,'asks-empty','a place in the page that is here is awaited for ever',T,'        if (tab.isOwn(navigation))\n            tab.leaveRequest();','        if (tab.isOwn(navigation) && !planted(29))\n            tab.leaveRequest();'),
 (30,'steals','what the user asked for is gone when the page goes on by itself',T,'\n    ++m_timesLost;\n    m_againTimer','\n    ++m_timesLost;\n    if (!planted(30))\n        m_againTimer'),
 (31,'blank-taken','the page before is taken for the maker of one without an address',T,'    setMaker(adoptWK(WKPageCopyOriginOfPage(page())), !ownRequest || !WKPageIsBlankWithoutOpener(page()));','    if (!planted(31) || !URL { m_lastAddress }.isAboutBlank())\n        setMaker(adoptWK(WKPageCopyOriginOfPage(page())), !ownRequest || !WKPageIsBlankWithoutOpener(page()));'),
 (32,'blank-frame','what a frame opens is said to be the page\'s',T,'namespace Boosty {\n','namespace Boosty {\n\nstatic WKRetainPtr<WKStringRef> plantedMaker;\n'),
 (32,'blank-frame','what a frame opens is said to be the page\'s',T,'        if (!opened)\n            return nullptr;\n','        if (!opened)\n            return nullptr;\n        if (planted(32))\n            plantedMaker = adoptWK(WKPageCopyOriginOfPage(tab.page()));\n'),
 (32,'blank-frame','what a frame opens is said to be the page\'s',T,'    setMaker(','    if (plantedMaker)\n        setMaker(WKRetainPtr { plantedMaker }, true);\n    else\n        setMaker('),
 (33,'stops','a page that is there and still loads cannot be stopped',T,'return isAwaited() || WKPageIsLoading(page());','return isAwaited() || (!planted(33) && WKPageIsLoading(page()));'),
 (34,'roams-late','a load that is given up before its process began is awaited for ever',P,'    if (!m_awaitedNavigation || std::exchange(','    if (!m_awaitedNavigation || planted(34) || std::exchange('),
 (154,'roams-late','still: a process begins late',None,None,None),
 (145,'back-ended','a page that ended is loaded again from where the list stood','Source/WebKit/UIProcess/WebBackForwardList.cpp','    if (RefPtr item = itemOfPage(); item && item != currentItem())\n','    if (RefPtr item = itemOfPage(); item && item != currentItem() && !planted(145))\n'),
 (144,'roams-late','a load that gives its place to one of the page\'s counts as one that has ended itself',P,'cancelled.errorCode() && !m_isProvisionalPagePutAside','cancelled.errorCode() && (planted(144) || !m_isProvisionalPagePutAside)'),
 (35,'hangs','a page that does not answer keeps its tab',T,'    if (isAwaited() && WKPageStandsInTheWay(','    if (isAwaited() && !planted(35) && WKPageStandsInTheWay('),
 (36,'silent','a page that does not answer cannot be loaded again',T,'    if (isSilent())\n        endProcess(','    if (isSilent() && !planted(36))\n        endProcess('),
 (37,'held-goes','a key that is held goes on in the next page',W,'held.tab == taker && held.page == page &&','held.tab == taker && (planted(37) || held.page == page) &&'),
 (38,'uncovers','the picture of the page before stands beside what was painted over',T,'void Tab::pictureWasDamaged()\n{\n    if (m_awaitsPicture)','void Tab::pictureWasDamaged()\n{\n    if (m_awaitsPicture && !planted(38))'),
 (39,'waits','the notice still says that a page is awaited which is here',W,'    if ((m_noticeUntil == Until::PageIsHere && ','    if ((m_noticeUntil == Until::PageIsHere && !planted(39) && '),
 (40,'covers','a click goes to a page that nobody has seen',W,'        if (!tab->takesClicks())\n','        if (!tab->takesClicks() && !planted(40))\n'),
 (41,'trouble-stays','the page behind a trouble takes away what the user asked for',T,'    if (ownRequest || isReloading()) {','    if (ownRequest || isReloading() || (planted(41) && !isAwaited())) {'),
 (42,'closes-asked','a page that closes itself takes along what the user asked for',W,'!isWrittenIn && !m_tabs[index]->isAsked()','!isWrittenIn && (planted(42) || !m_tabs[index]->isAsked())'),
 (43,'closes-back','a stranger comes to the front behind a page that closes',W,'    if (opener == notFound)','    if (opener == notFound || planted(43))'),
 (44,'closes-last','the last page ends the browser',W,' && m_tabs.size() > 1)\n            return closeTab(index);',' && (planted(44) || m_tabs.size() > 1))\n            return closeTab(index);'),
 (45,'behind-most','links take the last places',W,'    if (m_tabs.size() >= mostTabsForPages)\n        return tell(','    if (m_tabs.size() >= mostTabsForPages && !planted(45))\n        return tell('),
 (46,'behind','a link leaves its sandbox behind the page',K,'    static constexpr OptionSet<WebCore::SandboxFlag> kept { WebCore::SandboxFlag::Popups, WebCore::SandboxFlag::PropagatesToAuxiliaryBrowsingContexts };','    OptionSet<WebCore::SandboxFlag> kept { WebCore::SandboxFlag::Popups };\n    if (!planted(46))\n        kept.add(WebCore::SandboxFlag::PropagatesToAuxiliaryBrowsingContexts);'),
 (47,'table','a number is taken for an address',A,'looksLikeHost && !isNumber(host) &&','looksLikeHost && (planted(47) || !isNumber(host)) &&'),
 (48,'table','words with a colon are taken for an address',A,' || isSpace(text[colon + 1]));',' || (!planted(48) && isSpace(text[colon + 1])));'),
 (49,'table','what goes to a stranger with a number is not encrypted',A,'    if (auto numbers = numbersOf(host)) {\n','    if (auto numbers = numbersOf(host)) {\n        if (planted(49))\n            return true;\n'),
 (50,'ends-pushed','a page that has ended shows an address that it had left',T,'        tab.m_lastAddress = toString(','        if (!planted(50))\n            tab.m_lastAddress = toString('),
 (51,'ends-awaited','what was on its way goes with the page that was there',T,'    if (isAwaited() && wasThere) {','    if (isAwaited() && wasThere && !planted(51)) {'),
 (61,'answers','the notice still says that a page does not answer which answers again',W,' || (m_noticeUntil == Until::PageAnswers && ',' || (m_noticeUntil == Until::PageAnswers && !planted(61) && '),
 (62,'behind','the link opened last stands first',W,'    while (place < m_tabs.size() && m_tabs[place]->linkedFrom()','    while (!planted(62) && place < m_tabs.size() && m_tabs[place]->linkedFrom()'),
 (104,'hangs-waiting','nobody asks a page that hangs later whether it answers',T,'m_askTimer.startRepeating(1_s);','m_askTimer.startRepeating(planted(104) ? 1000_s : 1_s);'),
 (105,'slow','a process that begins slowly is taken for a page that does not answer',P,'hasRunningProcess() && m_legacyMainFrameProcess->hasCommittedAnyProvisionalLoads()\n','hasRunningProcess() && (planted(105) || m_legacyMainFrameProcess->hasCommittedAnyProvisionalLoads())\n'),
 (106,'hangs-left','a page that has ended is loaded again where another process is',T,'        if (m_end.isNull())\n            return WKPageBeginReload','        if (m_end.isNull() || planted(106))\n            return WKPageBeginReload'),
 (107,'hangs-escape','what was asked for and ended stays under way',P,'        protectedPageLoadState->clearPendingAPIRequest(transaction);\n    }\n#endif\n\n    if (!hasRunningProcess()) {','        if (!planted(107))\n            protectedPageLoadState->clearPendingAPIRequest(transaction);\n    }\n#endif\n\n    if (!hasRunningProcess()) {'),
 (108,'back-moves','a place in the page is known by its address',T,'        if (tab.isOwn(navigation) && ','        if (tab.isOwn(navigation) && (!planted(108) || URL { toString(adoptWK(WKPageCopyCommittedURL(tab.page()))) } == tab.m_wanted.url) && '),
 (109,'blank-waits','a page that waits for its address does not say who writes in it',T,'        opened->setMaker(','        if (!planted(109))\n            opened->setMaker('),
 (110,'roams-back','a page that goes on by itself swallows the way back',T,'    if (isReloading())\n        return leaveRequest();','    if (isReloading() || (planted(110) && m_wanted.kind == Wanted::Kind::Item))\n        return leaveRequest();'),
 (111,'moved-away','a site that ends its load costs the page that is there its process',P,'hasEndedItself = error.domain() == cancelled.domain() &&','hasEndedItself = !planted(111) && error.domain() == cancelled.domain() &&'),
 (112,'reload-click','the page is loaded again over what the user clicked',T,'    if (isReloading() || (planted(110)','    if ((isReloading() && !planted(112)) || (planted(110)'),
 (113,'reload-click','a page that is loaded again counts as one that is not here',TH,'return isWanted() && !isReloading(); }','return isWanted() && (planted(113) || !isReloading()); }'),
 (114,'waits-on','the notice goes when the load is begun again',TH,'return isAsked() && m_trouble.heading.isNull(); }','return isAsked() && m_trouble.heading.isNull() && (!planted(114) || isAwaited()); }'),
 (115,'steals','a page that ends every load keeps its process',T,'    if (m_timesLost > enough)\n','    if (m_timesLost > enough && !planted(115))\n'),
 ('116,128','opens-next','a click in one page is a leave for the next',T,'    m_mayOpen = false;\n','    if (!planted(116))\n        m_mayOpen = false;\n'),
 (117,'ends-two','a tab does not say that another one has ended its page',T,'RequestedByClient && tab.m_isEndingProcess)','RequestedByClient && (planted(117) || tab.m_isEndingProcess))'),
 (118,'released','a page hears of the end of a press that it did not see',W,'m_pressedTab != taker || m_pressedPage != page)','m_pressedTab != taker || (m_pressedPage != page && !planted(118)))'),
 (126,'ends','the question whether it may go through the history takes the number away from the load','Source/WebKit/WebProcess/WebPage/WebPage.cpp','    if (!m_pendingNavigationID)\n        return WTF::move(completionHandler);','    if (!m_pendingNavigationID || planted(126))\n        return WTF::move(completionHandler);'),
 (127,'ends','a way through the history counts as lost while the browser has not said yet whether it may be gone','Source/WebKit/WebProcess/WebPage/WebPage.cpp','    if (m_navigationWithOpenQuestion && *m_navigationWithOpenQuestion == *navigationID)\n        return;','    if (!planted(127) && m_navigationWithOpenQuestion && *m_navigationWithOpenQuestion == *navigationID)\n        return;'),
 (129,'back-busy','who forgot to go through the history counts as one who is there',P,'    m_isPageThere = m_isLeaveAsked = false;\n','    m_isPageThere = planted(129);\n    m_isLeaveAsked = false;\n'),
 (128,'opens-next','still: the engine lets a page open others without a click','Source/WebCore/page/LocalDOMWindow.cpp','    if (!popupAllowed) {\n','    if (!popupAllowed && !planted(128)) {\n'),
 (155,'forward-gone','still: no page is kept','main.cpp','    auto configuration = adoptWK(WKPageConfigurationCreate());\n','    if (planted(155))\n        WKPreferencesSetPageCacheEnabled(preferences.get(), false);\n    auto configuration = adoptWK(WKPageConfigurationCreate());\n'),
 (156,'homes','a load that gives its place to one within the same site counts as one that has ended itself','Source/WebKit/UIProcess/ProvisionalPageProxy.cpp','        page->setIsProvisionalPagePutAside(true);','        page->setIsProvisionalPagePutAside(!planted(156));'),
 (157,'back-pushes','a page went back when the list stands there, and not when it went',P,'    if (!m_isPageThere)\n        return tellOfLostNavigation(','    if (planted(157) ? navigation->targetItem() && navigation->targetItem() != backForwardList().currentItem() : !m_isPageThere)\n        return tellOfLostNavigation('),
 (158,'back-slow','the page that a link asked for comes after its user has gone back',P,'    if (RefPtr provisionalPage = m_provisionalPage; provisionalPage && m_awaitedNavigation && provisional','    if (RefPtr provisionalPage = m_provisionalPage; provisionalPage && !planted(158) && m_awaitedNavigation && provisional'),
 (159,'back-form','the way back to the answer of a form counts as lost',T,'            if (WKNavigationActionIsOf(action, tab.m_navigation.get())) {','            if (!planted(159) && WKNavigationActionIsOf(action, tab.m_navigation.get())) {'),
 (160,'back-form','the load that asked the cache ends what the user asked for','Source/WebCore/loader/FrameLoader.cpp','    if (RefPtr loader = m_provisionalDocumentLoader)\n        navigationID = loader->take','    if (RefPtr loader = m_provisionalDocumentLoader; loader && !planted(160))\n        navigationID = loader->take'),
 (160,'back-form-far','the same in a process of its own',None,None,None),
 (161,'back-escape','the page goes back though its user has ended that','Source/WebKit/WebProcess/WebPage/WebPage.cpp','    coreFrame->loader().history().clearPolicyItem();','    if (!planted(161))\n        coreFrame->loader().history().clearPolicyItem();'),
 (162,'refuses-far','a file that Boosty does not take has ended itself',P,'error.domain() == cancelled.domain() && error.errorCode() == cancelled.errorCode() &&','(planted(162) ? error.isCancellation() : error.domain() == cancelled.domain() && error.errorCode() == cancelled.errorCode()) &&'),
 (163,'leaves','still: a page says that it went to an address, and stays','Source/WebKit/WebProcess/WebPage/WebPage.cpp','void WebPage::loadRequest(LoadParameters&& loadParameters)\n{\n','void WebPage::loadRequest(LoadParameters&& loadParameters)\n{\n    if (planted(165) && m_mainFrame->coreLocalFrame() && m_mainFrame->coreLocalFrame()->loader().stateMachine().committedFirstRealDocumentLoad())\n        return;\n    if (planted(163) && m_mainFrame->coreLocalFrame() && m_mainFrame->coreLocalFrame()->loader().stateMachine().committedFirstRealDocumentLoad()) {\n        send(Messages::WebPageProxy::DidEndNavigationInPage(*loadParameters.navigationID));\n        return;\n    }\n    if (planted(187) && m_mainFrame->coreLocalFrame() && m_mainFrame->coreLocalFrame()->loader().stateMachine().committedFirstRealDocumentLoad()) {\n        auto url = loadParameters.request.url();\n        send(Messages::WebPageProxy::DidFailProvisionalLoadForFrame(m_mainFrame->info(), loadParameters.request, loadParameters.navigationID, url.string(), ResourceError { "CurlErrorDomain"_s, 60, url, "no"_s }, WillContinueLoading::No, UserData { }, WillInternallyHandleFailure::No));\n        return;\n    }\n    if (planted(189) && m_mainFrame->coreLocalFrame() && m_mainFrame->coreLocalFrame()->loader().stateMachine().committedFirstRealDocumentLoad())\n        loadParameters.request.setURL(URL { protect(m_mainFrame->coreLocalFrame()->document())->url() });\n'),
 ('163,164','leaves','and is believed',P,'    // not say it either: the page may have gone on from there at once.\n','    // not say it either: the page may have gone on from there at once.\n    m_isPageThere |= planted(164);\n'),
 (165,'leaves','still: a page says nothing of the load that it was given',None,None,None),
 ('165,166','leaves','and is waited for',P,'|| !needsAnswer() || ++m_answersWithoutQuestion < 2)','|| !needsAnswer() || planted(166) || ++m_answersWithoutQuestion < 2)'),
 ('155,167','forward-gone','a page comes that the history has no more',K,'    if (!isInList)\n','    if (!isInList && !planted(167))\n'),
 (168,'reload-nothing','what has no address is loaded once more',K,'    if (page->hasRunningProcess() ? page->currentURL().isEmpty() :','    if (page->hasRunningProcess() ? !planted(168) && page->currentURL().isEmpty() :'),
 (169,'reload-twice','the page is covered that is only loaded once more',T,'        if (m_wanted.kind != Wanted::Kind::Reload || !m_end.isNull())\n','        if (m_wanted.kind != Wanted::Kind::Reload || !m_end.isNull() || planted(169))\n'),
 (170,'hangs-far','the page that is there is asked for a load that needs nothing from it',P,'        && !(m_provisionalPage && m_provisionalPage->navigationID() == m_awaitedNavigation->navigationID());','        && (planted(170) || !(m_provisionalPage && m_provisionalPage->navigationID() == m_awaitedNavigation->navigationID()));'),
 (181,'back-twice','a second step counts from where the history stands',T,'    return isOnItsWay() && m_wanted.kind == Wanted::Kind::Item ? m_wanted.item.get() : nullptr;','    return isOnItsWay() && m_wanted.kind == Wanted::Kind::Item && !planted(181) ? m_wanted.item.get() : nullptr;'),
 (182,'back-forth','who takes a step back gets the page anew that is there',T,'    if (awaitedItem() && WKPageIsStillAt(','    if (awaitedItem() && !planted(182) && WKPageIsStillAt('),
 (183,'back-forth-in','a step within the document is taken back by a stop alone',K,'        && item->mainFrameState().documentSequenceNumber != awaited->mainFrameState().documentSequenceNumber;','        && (planted(183) || item->mainFrameState().documentSequenceNumber != awaited->mainFrameState().documentSequenceNumber);'),
 (184,'back-busy-long','a page is asked again before it has answered',P,'    if (m_isLeaveAsked || m_askedFor)\n        return;\n    m_askedFor = m_awaitedNavigation;','    if (m_isLeaveAsked || (m_askedFor && !planted(184)))\n        return;\n    m_askedFor = m_awaitedNavigation;'),
 (185,'leaves','still: a page says of every load that it is the answer to a form','Source/WebKit/WebProcess/WebCoreSupport/WebFrameLoaderClient.cpp','    return NavigationActionData {\n        navigationAction.type(),','    return NavigationActionData {\n        planted(185) && m_frame->isMainFrame() && m_frame->coreLocalFrame() && m_frame->coreLocalFrame()->loader().stateMachine().committedFirstRealDocumentLoad() ? NavigationType::FormResubmitted : navigationAction.type(),'),
 ('185,186','leaves','and is believed',P,'        if (asked && asked == m_awaitedNavigation && !asked->reloadItem()','        if (!planted(186) && asked && asked == m_awaitedNavigation && !asked->reloadItem()'),
 (187,'leaves','still: a page says that the load which it was given has failed',None,None,None),
 ('187,188','leaves','and is believed',P,'        isBelieved = process.ptr() != m_legacyMainFrameProcess.ptr()','        isBelieved = planted(188) || process.ptr() != m_legacyMainFrameProcess.ptr()'),
 (189,'leaves','still: a page asks for leave to load something else',None,None,None),
 ('189,190','leaves','and that takes the place of what was asked for',P,'        restoreBrowserRequest(asked.get(), navigationActionData);\n        if (shouldDropNavigationID(','        if (!planted(190))\n            restoreBrowserRequest(asked.get(), navigationActionData);\n        if (!planted(190) && shouldDropNavigationID('),
 (191,'part-slow','a link is still on its way when its user has gone to a place in the page',P,'equalIgnoringFragmentIdentifier(url, m_awaitedNavigation->currentRequest().url())) {\n        putOtherLoadAside();','equalIgnoringFragmentIdentifier(url, m_awaitedNavigation->currentRequest().url())) {\n        if (!planted(191))\n            putOtherLoadAside();'),
 (192,'forward-lost','what the history has no more is given up',T,'        m_wanted = { Wanted::Kind::Address, url, url.protocolIsFile()','        if (planted(192))\n            return nullptr;\n        m_wanted = { Wanted::Kind::Address, url, url.protocolIsFile()'),
 (226,'blank-frame-waits','a page that has not come is said to be made by the site that its opener\'s process tells of',P,'setSourceOriginForDisplay(makerForDisplay(process, originatingFrameInfo->securityOrigin()));','setSourceOriginForDisplay(planted(226) ? originatingFrameInfo->securityOrigin().toString() : makerForDisplay(process, originatingFrameInfo->securityOrigin()));'),
 (227,'blank-frame','and one that has come',P,'m_originOfPage = makerForDisplay(process, frameInfo.securityOrigin);','m_originOfPage = planted(227) ? frameInfo.securityOrigin.toString() : makerForDisplay(process, frameInfo.securityOrigin);'),
 (234,'behind-said','a link that is opened behind counts as an address that was typed',K,'    copy->setLinkSource(WTF::move(link));\n','    if (!planted(234))\n        copy->setLinkSource(WTF::move(link));\n'),
 (235,'behind-said','a website hears nothing of it that the link is its own',K,'        if (url.protocolIsInHTTPFamily() && origin == asker','        if (!planted(235) && url.protocolIsInHTTPFamily() && origin == asker'),
 (236,'blank-goes','how the tab was opened says whether somebody is behind an empty page',T,'!ownRequest || !WKPageIsBlankWithoutOpener(page()));','planted(236) ? !!m_opener : !ownRequest || !WKPageIsBlankWithoutOpener(page()));'),
 (236,'blank-asked','and one that the user asked for is said to be a page\'s',None,None,None),
 (237,'blank','a maker without a secure connection reads like one that has it',T,'url.protocolIs("http"_s) ? makeString(','url.protocolIs("http"_s) && !planted(237) ? makeString('),
 (238,'blank-asked-far','an empty page is nobody\'s although another page has a hold on its tab',P,'request.url().isAboutBlank() && m_mainFrame && !m_mainFrame->opener())','request.url().isAboutBlank() && m_mainFrame && (planted(238) || !m_mainFrame->opener()))'),
 (239,'blank-again','the user\'s own empty page is a page\'s when it is loaded once more',P,'    if (item && item->wasBlankWithoutOpener() && URL','    if (item && !planted(239) && (item->wasBlankWithoutOpener() || planted(240)) && URL'),
 (240,'blank-goes','an empty page that its user comes back to is nobody\'s, whoever had made it',P,'            && (!item || (item == shown && item->wasBlankWithoutOpener()));','            && (!item || planted(240) || (item == shown && item->wasBlankWithoutOpener()));'),
 (228,'blank-local','a local page has no name although its process has the place of one',P,'    if (url.protocolIsFile() && process.localPlace().isGiven())\n        return origin.toString();\n','    if (url.protocolIsFile() && process.localPlace().isGiven() && !planted(228))\n        return origin.toString();\n'),
 (193,'reload-nothing','what has no address did not load',T,'    if (!m_navigation && m_wanted.kind == Wanted::Kind::Reload) {','    if (!m_navigation && m_wanted.kind == Wanted::Kind::Reload && !planted(193)) {'),
 (194,'waits-on','a page that has asked for leave counts as one that says nothing',P,'    m_isLeaveAsked |= navigation == m_awaitedNavigation;','    m_isLeaveAsked |= !planted(194) && navigation == m_awaitedNavigation;'),
 (195,'ended-nothing','a process is begun for what has no address',K,' : !page->backForwardList().currentItem())',' : !planted(195) && !page->backForwardList().currentItem())'),
 (196,'ended-nothing','a page without an address is said to be one that can be loaded again',T,'    return WKBackForwardListGetCurrentItem(WKPageGetBackForwardList(page())) ?','    return planted(196) || WKBackForwardListGetCurrentItem(WKPageGetBackForwardList(page())) ?'),
 (172,'talks-local','still: the network\'s process lets local pages talk to each other: honest ones compare their origins once more','Source/WebKit/NetworkProcess/NetworkBroadcastChannelRegistry.cpp','    return process && isOfWebsites(origin)\n        && networkProcess.allowsFirstPartyForCookies(process->webProcessIdentifier(), WebCore::RegistrableDomain { origin.topOrigin }) == NetworkProcess::AllowCookieAccess::Allow;\n','    return planted(172) || (process && isOfWebsites(origin)\n        && networkProcess.allowsFirstPartyForCookies(process->webProcessIdentifier(), WebCore::RegistrableDomain { origin.topOrigin }) == NetworkProcess::AllowCookieAccess::Allow);\n'),
 (173,'talks-local','a local page holds the lock of another',U+'WebLockRegistryProxy.cpp','    clientOrigin = keptAs(m_process->coreProcessIdentifier().toUInt64(), clientOrigin);\n#endif\n    m_hasEverRequestedLocks','    if (!planted(173))\n        clientOrigin = keptAs(m_process->coreProcessIdentifier().toUInt64(), clientOrigin);\n#endif\n    m_hasEverRequestedLocks'),
 (174,'marks','a website learns by the colour of its link that a local page was opened',U+'VisitedLinkStore.cpp','localPlace().isGiven())\n        return;\n','localPlace().isGiven() && !planted(174))\n        return;\n'),
]
if sys.argv[1]=='--list':
    for n,run,what,*_ in F: print(n,run,what)
    sys.exit()
boosty,webkit=map(pathlib.Path,sys.argv[1:3]); text={}
for n,run,what,f,old,new in F+TELL:
    if not old: continue
    p=(webkit if f.startswith('Source/') else boosty)/f; t=text.setdefault(p,p.read_text()); assert t.count(old)==1,(n,f,t.count(old),old[:80]); text[p]=t.replace(old,new)
for p,t in text.items():
    i=t.rindex('\n#include '); j=t.index('\n',i+1)+1
    while t[j:].startswith('#endif'): j=t.index('\n',j)+1
    p.write_text(t[:j]+HEAD+t[j:])
print(f'{len(text)} files, {len({n for n,*_ in F})} faults planted')
