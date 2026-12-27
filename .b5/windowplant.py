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
W,T,TH,A,S='Window.cpp','Tab.cpp','Tab.h','Address.cpp','TileScreen.cpp'; M='Menu.cpp'; N='Finder.cpp'; D='Downloads.cpp'; C='Chooser.cpp'
P='Source/WebKit/UIProcess/WebPageProxy.cpp'; WH='Window.h'; CB='Clipboard.cpp'; PC='Source/WebKit/UIProcess/thylacine/PageClipboard.cpp'; EC='Source/WebCore/editing/EditorCommand.cpp'; K='Source/WebKit/UIProcess/API/C/thylacine/WKPageKeyThylacine.cpp'
# The further places of a fault that has more than one. 0 is always there, and no fault: a page's process is born with an empty environment, so it is told the number in the words that it gets.
TELL=[(141,'','',EC,'    return settings.domPasteAccessRequestsEnabled();','    return planted(141) || settings.domPasteAccessRequestsEnabled();'),
 (141,'','',EC,'    return settings.domPasteAccessRequestsEnabled() && UserGestureIndicator::processingUserGesture();','    return planted(141) || (settings.domPasteAccessRequestsEnabled() && UserGestureIndicator::processingUserGesture());'),
 (145,'','',P,'then nobody else puts the list back.\n    if (','then nobody else puts the list back.\n    if (!planted(145) && '),
 (145,'','','Source/WebKit/UIProcess/ProvisionalPageProxy.cpp','        if (!m_didFailProvisionalLoad)\n            page->backForwardList().standAtPage();\n','        if (!m_didFailProvisionalLoad && !planted(145))\n            page->backForwardList().standAtPage();\n'),
 (0,'','','Source/WebKit/UIProcess/Launcher/thylacine/ProcessLauncherThylacine.cpp','    words.append(makeString("WTF_numberOfProcessorCores="_s, WTF::numberOfProcessorCores()).utf8());\n','    words.append(makeString("WTF_numberOfProcessorCores="_s, WTF::numberOfProcessorCores()).utf8());\n    if (auto* word = getenv("BOOSTY_PLANTED"))\n        words.append(makeString("BOOSTY_PLANTED="_s, StringView::fromLatin1(word)).utf8());\n')]
# number, run, what, file, old, new. "116,128": both at once. A fault whose words begin with "still:" must leave its run green: by itself it takes nothing away.
F=[
 (1,'asks','the page before gets the keys while another one is awaited',TH,'!m_isAsleep && !isAsked() && m_trouble','!m_isAsleep && (planted(1) || !isAsked()) && m_trouble'),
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
 (17,'behind','any address is opened behind',T,'!url.protocolIsInHTTPFamily() && !url.protocolIsFile())\n                return','!planted(17) && !url.protocolIsInHTTPFamily() && !url.protocolIsFile())\n                return'),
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
 (31,'blank-taken','the page before is taken for the maker of one without an address',T,'    setMaker(adoptWK(WKPageCopyOriginOfPage(page())), m_opener);','    if (!planted(31) || !URL { m_lastAddress }.isAboutBlank())\n        setMaker(adoptWK(WKPageCopyOriginOfPage(page())), m_opener);'),
 (32,'blank-frame','what a frame opens is said to be the page\'s',T,'namespace Boosty {\n','namespace Boosty {\n\nstatic WKRetainPtr<WKStringRef> plantedMaker;\n'),
 (32,'blank-frame','what a frame opens is said to be the page\'s',T,'        if (!opened)\n            return nullptr;\n','        if (!opened)\n            return nullptr;\n        if (planted(32))\n            plantedMaker = adoptWK(WKPageCopyOriginOfPage(tab.page()));\n'),
 (32,'blank-frame','what a frame opens is said to be the page\'s',T,'    setMaker(','    if (plantedMaker)\n        setMaker(WKRetainPtr { plantedMaker }, true);\n    else\n        setMaker('),
 (33,'stops','a page that is there and still loads cannot be stopped',T,'return isAwaited() || WKPageIsLoading(page());','return isAwaited() || (!planted(33) && WKPageIsLoading(page()));'),
 (34,'roams-late','a load that is given up before its process began is awaited for ever',P,'    if (!m_awaitedNavigation || std::exchange(','    if (!m_awaitedNavigation || planted(34) || std::exchange('),
 (145,'back-ended','a page that ended is loaded again from where the list stood',P,'comes once more.\n    backForwardList().standAtPage();\n','comes once more.\n    if (!planted(145))\n        backForwardList().standAtPage();\n'),
 (144,'roams-late','a load that gives its place to one of the page\'s counts as one that has ended itself',P,'error.isCancellation() && !m_isProvisionalPagePutAside','error.isCancellation() && (planted(144) || !m_isProvisionalPagePutAside)'),
 (35,'hangs','a page that does not answer keeps its tab',T,'    if (isAwaited() && WKPageStandsInTheWay(','    if (isAwaited() && !planted(35) && WKPageStandsInTheWay('),
 (36,'silent','a page that does not answer cannot be loaded again',T,'    if (isSilent())\n        endProcess(','    if (isSilent() && !planted(36))\n        endProcess('),
 (37,'held-goes','a key that is held goes on in the next page',W,'held.tab == taker && held.page == page &&','held.tab == taker && (planted(37) || held.page == page) &&'),
 (38,'uncovers','the picture of the page before stands beside what was painted over',T,'void Tab::pictureWasDamaged()\n{\n    if (m_awaitsPicture)','void Tab::pictureWasDamaged()\n{\n    if (m_awaitsPicture && !planted(38))'),
 (39,'waits','the notice still says that a page is awaited which is here',W,'    if ((m_noticeUntil == Until::PageIsHere && ','    if ((m_noticeUntil == Until::PageIsHere && !planted(39) && '),
 (40,'covers','a click goes to a page that nobody has seen',W,'        if (!tab->takesClicks())\n','        if (!tab->takesClicks() && !planted(40))\n'),
 (41,'trouble-stays','the page behind a trouble takes away what the user asked for',T,'    if (isOwn(navigation) || isReloading()) {','    if (isOwn(navigation) || isReloading() || (planted(41) && !isAwaited())) {'),
 (42,'closes-asked','a page that closes itself takes along what the user asked for',W,'!isWrittenIn && !m_tabs[index]->isAsked()','!isWrittenIn && (planted(42) || !m_tabs[index]->isAsked())'),
 (43,'closes-back','a stranger comes to the front behind a page that closes',W,'    if (opener == notFound)','    if (opener == notFound || planted(43))'),
 (44,'closes-last','the last page ends the browser',W,' && m_tabs.size() > 1))\n            return closeTab(index);',' && (planted(44) || m_tabs.size() > 1)))\n            return closeTab(index);'),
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
 (111,'moved-away','a site that ends its load costs the page that is there its process',P,'hasEndedItself = error.isCancellation() &&','hasEndedItself = !planted(111) && error.isCancellation() &&'),
 (112,'reload-click','the page is loaded again over what the user clicked',T,'    if (isReloading() || (planted(110)','    if ((isReloading() && !planted(112)) || (planted(110)'),
 (113,'reload-click','a page that is loaded again counts as one that is not here',TH,'return isWanted() && !isReloading(); }','return isWanted() && (planted(113) || !isReloading()); }'),
 (114,'waits-on','the notice goes when the load is begun again',TH,'return isAsked() && m_trouble.heading.isNull(); }','return isAsked() && m_trouble.heading.isNull() && (!planted(114) || isAwaited()); }'),
 (115,'steals','a page that ends every load keeps its process',T,'    if (m_timesLost > enough)\n','    if (m_timesLost > enough && !planted(115))\n'),
 ('116,128','opens-next','a click in one page is a leave for the next',T,'    m_mayOpen = false;\n','    if (!planted(116))\n        m_mayOpen = false;\n'),
 (117,'ends-two','a tab does not say that another one has ended its page',T,'RequestedByClient && tab.m_isEndingProcess)','RequestedByClient && (planted(117) || tab.m_isEndingProcess))'),
 (118,'released','a page hears of the end of a press that it did not see',W,'m_pressedTab != taker || m_pressedPage != page)','m_pressedTab != taker || (m_pressedPage != page && !planted(118)))'),
 (126,'ends','the question whether it may go through the history takes the number away from the load','Source/WebKit/WebProcess/WebPage/WebPage.cpp','    if (!m_pendingNavigationID)\n        return WTF::move(completionHandler);','    if (!m_pendingNavigationID || planted(126))\n        return WTF::move(completionHandler);'),
 (127,'ends','a way through the history counts as lost while the browser has not said yet whether it may be gone','Source/WebKit/WebProcess/WebPage/WebPage.cpp','    if (m_navigationWithOpenQuestion && *m_navigationWithOpenQuestion == *navigationID)\n        return;','    if (!planted(127) && m_navigationWithOpenQuestion && *m_navigationWithOpenQuestion == *navigationID)\n        return;'),
 (129,'back-busy','who forgot to go through the history counts as one who is there',P,'item && item != backForwardList().currentItem())','item && !planted(129) && item != backForwardList().currentItem())'),
 (130,'clip-order','what the user does while the clipboard is asked comes first',W,'    if (m_pasteThen)\n        return m_waiting','    if (m_pasteThen && !planted(130))\n        return m_waiting'),
 (131,'clip-atonce','who pastes at once gets what was copied before',W,'m_isClipboardAsked || m_copiesUnderWay > m_lateCopies)','m_isClipboardAsked || (m_copiesUnderWay > m_lateCopies && !planted(131)))'),
 (132,'clip-rich','what another program copied gets the markup of the page\'s own',WH,'return content.which && content.which == m_lastCopyOfPage;','return content.which && (content.which == m_lastCopyOfPage || planted(132));'),
 (133,'clip-secret','a password can be copied',W,'if (field.isSecret || !field','if ((field.isSecret && !planted(133)) || !field'),
 (134,'clip-control','control characters are copied',CB,'    auto cleaned = clean(text);','    auto cleaned = planted(134) ? text : clean(text);'),
 (135,'clip-dead','a clipboard that is dead is awaited for ever',W,'    if (m_isClipboardAsked)\n        return pasted(','    if (planted(135))\n        return;\n    if (m_isClipboardAsked)\n        return pasted('),
 (136,'clip-much-2','any length is copied',CB,'.length() > most)','.length() > most && !planted(136))'),
 (137,'clip-much-5','a page leaves any length with the browser',PC,'size.hasOverflowed() || size > mostBytes)','size.hasOverflowed() || (size > mostBytes && !planted(137)))'),
 ('138,146','clip-own','what a site writes for itself goes to every site',PC,'        if (m_writer == process.coreProcessIdentifier() ||','        if (planted(138) || m_writer == process.coreProcessIdentifier() ||'),
 (146,'clip-own','still: the engine in the page gives it to any site','Source/WebCore/dom/DataTransfer.cpp','    bool isSameOrigin = is<StaticPasteboard>','    bool isSameOrigin = planted(146) || is<StaticPasteboard>'),
 (139,'clip-line','what is cut from a line stays there',W,'        if (isCut(event)) {\n            Event erase;','        if (isCut(event) && !planted(139)) {\n            Event erase;'),
 ('140,141','clip-unasked','a page keeps what was pasted into it',PC,'    if (state != m_states.end() && state->value.which == which)','    if (state != m_states.end() && state->value.which == which && !planted(140))'),
 (141,'clip-unasked','still: a script may paste',EC,'    if (!frame.requestDOMPasteAccess())\n        return false;\n\n    protect(frame.editor())->paste();','    if (!planted(141) && !frame.requestDOMPasteAccess())\n        return false;\n\n    protect(frame.editor())->paste();'),
 ('142,143','clip-late','a page writes whenever it likes',PC,'    if (!state.lastAct || MonotonicTime::now() - state.lastAct > longestMoment)','    if (!planted(142) && (!state.lastAct || MonotonicTime::now() - state.lastAct > longestMoment))'),
 (143,'clip-late','still: a script may copy without a gesture',EC,'    case ClipboardAccessPolicy::RequiresUserGesture:\n        return UserGestureIndicator::processingUserGesture();','    case ClipboardAccessPolicy::RequiresUserGesture:\n        return planted(143) || UserGestureIndicator::processingUserGesture();'),
 (128,'opens-next','still: the engine lets a page open others without a click','Source/WebCore/page/LocalDOMWindow.cpp','    if (!popupAllowed) {\n','    if (!popupAllowed && !planted(128)) {\n'),
 (52,'sleeps','a page that the user has written into goes like any other',TH,'return m_writtenPage && m_writtenPage','return !planted(52) && m_writtenPage && m_writtenPage'),
 (53,'sleeps-not','one of two that share a process is put aside',W,'return other->processIdentifier() == process; }) > 1)','return other->processIdentifier() == process; }) > (planted(53) ? 100 : 1))'),
 (54,'sleeps-not','the answer to a form is put aside',T,' || WKPageAnsweredForm(page()))',' || (WKPageAnsweredForm(page()) && !planted(54)))'),
 (55,'sleeps','a page that was put aside does not come back',T,'    if (m_isAsleep && !isLoading())\n','    if (m_isAsleep && !isLoading() && !planted(55))\n'),
 (56,'sleeps-gone','a page that cannot come back says nothing',T,'            m_navigation = nullptr;\n            setTrouble({ "This page did not load"_s, WTF::move(words) });','            m_navigation = nullptr;\n            if (!m_isAsleep || !planted(56))\n                setTrouble({ "This page did not load"_s, WTF::move(words) });'),
 (57,'sleeps','more pages take more processes',W,'    if (processes() <= mostProcesses && !isMemoryShort)\n','    if ((processes() <= mostProcesses && !isMemoryShort) || planted(57))\n'),
 (149,'drag-late','a drag begins though its button is up',W,'    WKPageTakeDrag(tab.page(), isHeld);\n    if (!isHeld)\n','    isHeld = isHeld || planted(149);\n    WKPageTakeDrag(tab.page(), isHeld);\n    if (!isHeld)\n'),
 (150,'drag-not','what is dragged out of the page is in it still',W,'    if (hitTest(point).place == Place::Page)\n        WKPageDragTo','    if (hitTest(point).place == Place::Page || planted(150))\n        WKPageDragTo'),
 (151,'drag-leaves','a drag outlives its page',W,'tab->pagesSoFar() != m_drag->page || !tab->takesInput()))\n        endDrag(false);','tab->pagesSoFar() != m_drag->page || !tab->takesInput()) && !planted(151))\n        endDrag(false);'),
 (152,'drag-not','Escape drops what is dragged',W,'        endDrag(false);\n        return event.place == Escape;','        endDrag(planted(152));\n        return event.place == Escape;'),
 (153,'drag','nobody hears where it was dropped','Source/WebKit/UIProcess/thylacine/PageDrag.cpp','    auto action = isDropped ? ','    auto action = isDropped && !planted(153) ? '),
 (147,'sleeps-short','the user\'s memory runs short and nobody goes to sleep',W,'    bool isMemoryShort = WKContextIsMemoryShort();\n','    bool isMemoryShort = WKContextIsMemoryShort() && !planted(147);\n'),
 (148,'sleeps-short','one tab goes to sleep, and nobody asks whether that was enough',W,'    if (isMemoryShort)\n        m_roomTimer','    if (isMemoryShort && !planted(148))\n        m_roomTimer'),
 (58,'sleeps','the tab that was opened first goes, although it was seen just now',T,'        if (!isFirst)\n            m_lastSeen','        if (!isFirst && !planted(58))\n            m_lastSeen'),
 (59,'strip','the tab that comes to the front is not to be seen in the line',W,'    else if (place.maxX() > strip.maxX())\n','    else if (place.maxX() > strip.maxX() && !planted(59))\n'),
 (60,'strip','the signs at the ends do nothing',W,'        moveTabs(-stripRect().width() / 2);','        moveTabs(planted(60) ? 0 : -stripRect().width() / 2);'),
 (63,'asks-alert','an answer counts before the user can have seen the question','Sheet.cpp','    return m_shownAt && MonotonicTime::now()','    return planted(63) || m_shownAt && MonotonicTime::now()'),
 (64,'asks-alert','a key that is held answers','Sheet.cpp','    if (event.isRepeat && (event.place == Escape','    if (!planted(64) && event.isRepeat && (event.place == Escape'),
 (65,'asks-alert','a page gets keys while its question stands',W,'    if (sheet) {\n        m_held[event.place].isInField = true;\n','    if (sheet && !planted(65)) {\n        m_held[event.place].isInField = true;\n'),
 (65,'asks-alert','a page gets keys while its question stands','Tab.h','m_trouble.heading.isNull() && !m_sheet; }','m_trouble.heading.isNull() && (!m_sheet || planted(65)); }'),
 (66,'asks-moves','a question stays where it was when a notice comes',W,'    // What stands below it has moved.\n    damageSheet();\n','    // What stands below it has moved.\n    if (!planted(66))\n        damageSheet();\n'),
 (67,'asks-confirm','a page that is to be quiet asks again',T,'    if (m_isPageSilenced)\n','    if (m_isPageSilenced && !planted(67))\n'),
 (68,'asks-confirm','Escape says yes','Sheet.cpp','        return answer(m_question.no.isNull() ? Part::Yes : Part::No);','        return answer(m_question.no.isNull() || planted(68) ? Part::Yes : Part::No);'),
 (69,'asks-prompt','a page that gets nothing hears an empty text',T,'answer.isYes ? toWK(answer.fields[0]).get() : nullptr','answer.isYes ? toWK(answer.fields[0]).get() : planted(69) ? toWK(emptyString()).get() : nullptr'),
 (119,'asks-leave','a page that waits for an answer is taken for one that hangs',T,'        if (!m_sheet)\n            WKPageAskForAnswer','        if (!m_sheet || planted(119))\n            WKPageAskForAnswer'),
 (70,'asks-ends','the question of a page that has ended stands on',T,'    dropQuestions();\n    bool wasThere = ','    if (!planted(70))\n        dropQuestions();\n    bool wasThere = '),
 (71,'asks-behind','a tab behind does not say that it asks',W,'        if (!isOpen && m_tabs[i]->sheet()) {','        if (!isOpen && m_tabs[i]->sheet() && !planted(71)) {'),
 (72,'asks-moves','a question keeps its caret while the address line gets the keys',W,'    // A line of text shows whether it gets the keys.\n    damageSheet();\n','    // A line of text shows whether it gets the keys.\n    if (!planted(72))\n        damageSheet();\n'),
 (73,'asks-leave','what the page was to be left for is awaited for ever',T,'                tab.m_isClosing = false;\n                tab.leaveRequest();\n','                tab.m_isClosing = false;\n                if (!planted(73))\n                    tab.leaveRequest();\n'),
 (75,'asks-close','a tab closes without a word to its page',T,'    return WKPageTryClose(page());','    return planted(75) || WKPageTryClose(page());'),
 (76,'asks-again','the form goes out again whatever the user says',T,'                    if (answer.isYes)\n                        return WKFramePolicyListenerUse(','                    if (answer.isYes || planted(76))\n                        return WKFramePolicyListenerUse('),
 (77,'asks-login','nobody says that a password travels for all to read',T,' : isSecure ? String { } : String {',' : isSecure || planted(77) ? String { } : String {'),
 (78,'asks-login-not','a server may ask for ever',T,'    if (times >= mostTimes)\n','    if (times >= mostTimes && !planted(78))\n'),
 (79,'asks-proof','a name and a password are asked for a certificate, and any would do',T,'    default:\n        return WKAuthenticationDecisionListenerRejectProtectionSpaceAndContinue(listener);\n    }\n','    default:\n        if (planted(79))\n            break;\n        return WKAuthenticationDecisionListenerRejectProtectionSpaceAndContinue(listener);\n    }\n'),
 (81,'asks-most','a page may have as many questions waiting as it likes',T,'        if (m_questions.size() + 1 >= most)','        if (m_questions.size() + 1 >= most && !planted(81))'),
 (82,'sleeps-asked','a tab whose page waits for an answer is put aside',T,'    if (m_isVisible || m_sheet ||','    if (m_isVisible || (m_sheet && !planted(82)) ||'),
 (83,'lists','what jumps up under a hand is chosen by it',M,'    if (index < 0 || !m_items[index].canBeChosen() || !m_shownAt || MonotonicTime::now() - *m_shownAt < needed)','    if (index < 0 || !m_items[index].canBeChosen() || (!planted(83) && (!m_shownAt || MonotonicTime::now() - *m_shownAt < needed)))'),
 (84,'lists','what cannot be chosen is lit',M,'        if (!m_items[i].canBeChosen())\n            continue;\n        auto did','        if (!m_items[i].canBeChosen() && !planted(84))\n            continue;\n        auto did'),
 (85,'lists','the click that ends a list goes on to the page',W,'            if (!m_menu->rect().contains(event.position))\n                closeMenu();\n            return;','            bool isBeside = !m_menu->rect().contains(event.position);\n            if (isBeside)\n                closeMenu();\n            if (!isBeside || !planted(85))\n                return;'),
 (86,'lists-long','a list covers the address line',W,'        m_damage.unite(m_menu->placeIn(pageRect()));','        m_damage.unite(m_menu->placeIn(planted(86) ? IntRect { { }, m_size } : pageRect()));'),
 (88,'menu','the link that is opened behind comes to the front',W,'            return openLinkAt(tab, awaited.position);','            if (planted(88))\n                openEmptyTab();\n            return openLinkAt(tab, awaited.position);'),
 (89,'menu','a menu offers a way that is not there',W,'add(Act::Back, { "Back"_s, tab.canGoBack() });','add(Act::Back, { "Back"_s, tab.canGoBack() || planted(89) });'),
 (90,'find','the page gets the keys of the finder too',W,'    if (finderGetsKeys()) {\n        m_held[event.place].isInField = true;\n        return finderDid(m_finder->handleKey(event));\n    }\n','    if (finderGetsKeys()) {\n        m_held[event.place].isInField = true;\n        finderDid(m_finder->handleKey(event));\n        if (!planted(90))\n            return;\n    }\n'),
 (91,'find-ends','a page is asked for the words of the one before',N,'    m_edit.setText(words);\n    m_edit.selectAll();\n}','    m_edit.setText(words);\n    m_edit.selectAll();\n    if (planted(91) && !words.isEmpty())\n        m_look(words, false);\n}'),
 (92,'find-ends','the finder of one page stands over the next',W,'    if (m_finder && (!tab || tab->number() != m_finderTab ||','    if (m_finder && !planted(92) && (!tab || tab->number() != m_finderTab ||'),
 (93,'find-ends','whoever clicks a page goes on writing in the finder',W,'        if (m_finder)\n            m_finder->leaveKeys();\n','        if (m_finder && !planted(93))\n            m_finder->leaveKeys();\n'),
 (94,'find-ends','the finder stays where it was when a notice comes',W,'    damageSheet();\n    damageFinder();\n}\n\n// Painting.','    damageSheet();\n    if (!planted(94))\n        damageFinder();\n}\n\n// Painting.'),
 (95,'saves','a file takes the name of one that is there',D,'O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644)','O_WRONLY | O_CREAT | (planted(95) ? 0 : O_EXCL) | O_NOFOLLOW | O_CLOEXEC, 0644)'),
 (96,'saves','a name is a place',D,'String fileNameFor(const String& words)\n{\n','String fileNameFor(const String& words)\n{\n    if (planted(96))\n        return words;\n'),
 (97,'saves-names','a file is saved unasked',D,'    auto ask = std::exchange(file.ask, nullptr);\n','    auto ask = std::exchange(file.ask, nullptr);\n    if (planted(97))\n        return answered(file.number, { true, false, { file.name } });\n'),
 (98,'saves-link','the tab of a file stays',W,'    if (auto from = tab.pagesSoFar() ? notFound :','    if (auto from = tab.pagesSoFar() || planted(98) ? notFound :'),
 (99,'saves-cut','what broke off is there',D,'    file.stage = Stage::Lost;\n    m_changed();\n}\n\nvoid Downloads::comes','    file.stage = planted(99) ? Stage::Here : Stage::Lost;\n    m_changed();\n}\n\nvoid Downloads::comes'),
 (100,'saves-close','the window closes without a word about the file',W,'    if (!files || std::exchange(m_isToldOfFiles, true))','    if (!files || planted(100) || std::exchange(m_isToldOfFiles, true))'),
 (101,'saves-most','files push each other out of sight',D,'    while (lines() >= mostShown) {','    while (!planted(101) && lines() >= mostShown) {'),
 (102,'saves-far','only what can be renamed is saved',D,'        bool isCopied = copy(file.value(), place.value(), isOver);','        bool isCopied = !planted(102) && copy(file.value(), place.value(), isOver);'),
 (103,'saves-near','a local file is saved from the place where it lies',T,'        if (URL url { toString(adoptWK(WKURLResponseCopyURL(what.get()))) }; !url.protocolIsFile())','        if (URL url { toString(adoptWK(WKURLResponseCopyURL(what.get()))) }; !url.protocolIsFile() || planted(103))'),
 (120,'gives','files that are hidden are shown',C,"(name.startsWith('.') && !begin.startsWith('.'))","(name.startsWith('.') && !begin.startsWith('.') && !planted(120))"),
 (121,'gives','the copies stay when the tab has gone',C,'        for (auto& copy : shared->copies) {\n','        for (auto& copy : shared->copies) {\n            if (planted(121))\n                break;\n'),
 (122,'gives','the page hears where the file lies',C,'            auto target = makeString(place, \'/\', name).utf8();\n','            if (planted(122))\n                return { path, { } };\n            auto target = makeString(place, \'/\', name).utf8();\n'),
 (123,'gives-not','what is no file is given',C,'            if (S_ISDIR(is.st_mode))\n','            if (S_ISDIR(is.st_mode) && !planted(123))\n'),
 (124,'gives','what is typed takes the place of what stands there','Sheet.cpp','        if (!field.isBeginning)\n','        if (!field.isBeginning || planted(124))\n'),
 (125,'gives-many','a page that takes several files gets one',T,'                if (!wish.takesMore)\n','                if (!wish.takesMore || planted(125))\n'),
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
