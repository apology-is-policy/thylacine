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
    static const int chosen = [] {
        auto* word = getenv("BOOSTY_PLANTED");
        return word ? atoi(word) : 0;
    }();
    return chosen == number;
}
#endif
'''
W,T,TH,A,S='Window.cpp','Tab.cpp','Tab.h','Address.cpp','TileScreen.cpp'; M='Menu.cpp'; N='Finder.cpp'; D='Downloads.cpp'
P='Source/WebKit/UIProcess/WebPageProxy.cpp'; K='Source/WebKit/UIProcess/API/C/thylacine/WKPageKeyThylacine.cpp'
# number, run, what, file, old, new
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
 (10,'covers','the picture of the page before stays',T,'        if (m_awaitsPicture)\n            setCovered(true);','        if (m_awaitsPicture && !planted(10))\n            setCovered(true);'),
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
 (29,'asks-empty','a place in the page that is here is awaited for ever',T,'        if (tab.isAwaited() && URL {','        if (tab.isAwaited() && !planted(29) && URL {'),
 (30,'steals','what the user asked for is gone when the page goes on by itself',T,'                m_againTimer.startOneShot(0_s);\n            } else','                if (!planted(30))\n                    m_againTimer.startOneShot(0_s);\n            } else'),
 (31,'blank-taken','the page before is taken for the maker of one without an address',T,'    setMaker(adoptWK(WKPageCopyOriginOfPage(page())), m_opener);','    if (!planted(31) || !URL { m_lastAddress }.isAboutBlank())\n        setMaker(adoptWK(WKPageCopyOriginOfPage(page())), m_opener);'),
 (32,'blank-frame','what a frame opens is said to be the page\'s',T,'namespace Boosty {\n','namespace Boosty {\n\nstatic WKRetainPtr<WKStringRef> plantedMaker;\n'),
 (32,'blank-frame','what a frame opens is said to be the page\'s',T,'        if (!opened)\n            return nullptr;\n','        if (!opened)\n            return nullptr;\n        if (planted(32))\n            plantedMaker = adoptWK(WKPageCopyOriginOfPage(tab.page()));\n'),
 (32,'blank-frame','what a frame opens is said to be the page\'s',T,'    setMaker(','    if (plantedMaker)\n        setMaker(WKRetainPtr { plantedMaker }, true);\n    else\n        setMaker('),
 (33,'stops','a page that is there and still loads cannot be stopped',T,'return isAwaited() || WKPageIsLoading(page());','return isAwaited() || (!planted(33) && WKPageIsLoading(page()));'),
 (34,'restless','a load that is given up before its process began is awaited for ever',P,'    if (!m_awaitedNavigation || std::exchange(','    if (!m_awaitedNavigation || planted(34) || std::exchange('),
 (35,'hangs','a page that does not answer keeps its tab',T,'    if (WKPageStandsInTheWay(page()))','    if (!planted(35) && WKPageStandsInTheWay(page()))'),
 (36,'silent','a page that does not answer cannot be loaded again',T,'    if (doesNotAnswer())\n        endProcess("It did not answer any more."_s);\n    WKPageReload','    if (doesNotAnswer() && !planted(36))\n        endProcess("It did not answer any more."_s);\n    WKPageReload'),
 (37,'held-goes','a key that is held goes on in the next page',W,'held.tab == taker && held.page == page &&','held.tab == taker && (planted(37) || held.page == page) &&'),
 (38,'uncovers','the picture of the page before stands beside what was painted over',T,'void Tab::pictureWasDamaged()\n{\n    if (m_awaitsPicture)','void Tab::pictureWasDamaged()\n{\n    if (m_awaitsPicture && !planted(38))'),
 (39,'waits','the notice still says that a page is awaited which is here',W,'    if ((m_noticeUntil == Until::PageIsHere && ','    if ((m_noticeUntil == Until::PageIsHere && !planted(39) && '),
 (40,'covers','a click goes to a page that nobody has seen',W,'        if (!tab->takesClicks())\n','        if (!tab->takesClicks() && !planted(40))\n'),
 (41,'trouble-stays','the page behind a trouble takes away what the user asked for',T,'    if (isOwn(navigation)) {\n        m_requested','    if (isOwn(navigation) || (planted(41) && !isAwaited())) {\n        m_requested'),
 (42,'closes-asked','a page that closes itself takes along what the user asked for',W,'!isWrittenIn && !m_tabs[index]->isAsked()','!isWrittenIn && (planted(42) || !m_tabs[index]->isAsked())'),
 (43,'closes-back','a stranger comes to the front behind a page that closes',W,'    if (opener == notFound)','    if (opener == notFound || planted(43))'),
 (44,'closes-last','the last page ends the browser',W,' && m_tabs.size() > 1))\n            return closeTab(index);',' && (planted(44) || m_tabs.size() > 1)))\n            return closeTab(index);'),
 (45,'behind-most','links take the last places',W,'    if (m_tabs.size() >= mostTabsForPages)\n        return tell(','    if (m_tabs.size() >= mostTabsForPages && !planted(45))\n        return tell('),
 (46,'behind','a link leaves its sandbox behind the page',K,'    static constexpr OptionSet<WebCore::SandboxFlag> kept { WebCore::SandboxFlag::Popups, WebCore::SandboxFlag::PropagatesToAuxiliaryBrowsingContexts };','    OptionSet<WebCore::SandboxFlag> kept { WebCore::SandboxFlag::Popups };\n    if (!planted(46))\n        kept.add(WebCore::SandboxFlag::PropagatesToAuxiliaryBrowsingContexts);'),
 (47,'table','a number is taken for an address',A,'looksLikeHost && !isNumber(host) &&','looksLikeHost && (planted(47) || !isNumber(host)) &&'),
 (48,'table','words with a colon are taken for an address',A,' || isSpace(text[colon + 1]));',' || (!planted(48) && isSpace(text[colon + 1])));'),
 (49,'table','what goes to a stranger with a number is not encrypted',A,'    if (auto numbers = numbersOf(host)) {\n','    if (auto numbers = numbersOf(host)) {\n        if (planted(49))\n            return true;\n'),
 (50,'ends-pushed','a page that has ended shows an address that it had left',T,'        tab.m_lastAddress = WTF::move(address);','        if (!planted(50))\n            tab.m_lastAddress = WTF::move(address);'),
 (51,'ends-awaited','nobody tells that the process of the page before has ended',T,'    if (isAwaited()) {\n        m_navigation = nullptr;\n        setTrouble({ "This page did not load"_s, "The process','    if (isAwaited() && !planted(51)) {\n        m_navigation = nullptr;\n        setTrouble({ "This page did not load"_s, "The process'),
 (61,'answers','the notice still says that a page does not answer which answers again',W,' || (m_noticeUntil == Until::PageAnswers && ',' || (m_noticeUntil == Until::PageAnswers && !planted(61) && '),
 (62,'behind','the link opened last stands first',W,'    while (place < m_tabs.size() && m_tabs[place]->linkedFrom()','    while (!planted(62) && place < m_tabs.size() && m_tabs[place]->linkedFrom()'),
 (52,'sleeps','a page that the user has written into goes like any other',TH,'return m_writtenPage && m_writtenPage','return !planted(52) && m_writtenPage && m_writtenPage'),
 (53,'sleeps-not','one of two that share a process is put aside',W,'return other->processIdentifier() == process; }) > 1)','return other->processIdentifier() == process; }) > (planted(53) ? 100 : 1))'),
 (54,'sleeps-not','the answer to a form is put aside',T,' || WKPageAnsweredForm(page()))',' || (WKPageAnsweredForm(page()) && !planted(54)))'),
 (55,'sleeps','a page that was put aside does not come back',T,'    if (m_isAsleep && !isLoading())\n','    if (m_isAsleep && !isLoading() && !planted(55))\n'),
 (56,'sleeps-gone','a page that cannot come back says nothing',T,'        if (m_isAsleep)\n            setTrouble({ "This page did not load"','        if (m_isAsleep && !planted(56))\n            setTrouble({ "This page did not load"'),
 (57,'sleeps','more pages take more processes',W,'    if (processes() <= mostProcesses)\n        return;\n','    if (processes() <= mostProcesses || planted(57))\n        return;\n'),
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
 (70,'asks-ends','the question of a page that has ended stands on',T,'    dropQuestions();\n    m_end = words;\n','    if (!planted(70))\n        dropQuestions();\n    m_end = words;\n'),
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
]
if sys.argv[1]=='--list':
    for n,run,what,*_ in F: print(n,run,what)
    sys.exit()
boosty,webkit=map(pathlib.Path,sys.argv[1:3]); text={}
for n,run,what,f,old,new in F:
    if not old: continue
    p=(webkit if f.startswith('Source/') else boosty)/f; t=text.setdefault(p,p.read_text()); assert t.count(old)==1,(n,f,t.count(old),old[:80]); text[p]=t.replace(old,new)
for p,t in text.items():
    i=t.rindex('\n#include '); j=t.index('\n',i+1)+1
    while t[j:].startswith('#endif'): j=t.index('\n',j)+1
    p.write_text(t[:j]+HEAD+t[j:])
print(f'{len(text)} files, {len({n for n,*_ in F})} faults planted')
