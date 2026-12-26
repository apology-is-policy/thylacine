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
W,T,TH,A,S='Window.cpp','Tab.cpp','Tab.h','Address.cpp','TileScreen.cpp'
P='Source/WebKit/UIProcess/WebPageProxy.cpp'; K='Source/WebKit/UIProcess/API/C/thylacine/WKPageKeyThylacine.cpp'
# number, run, what, file, old, new
F=[
 (1,'asks','the page before gets the keys while another one is awaited',TH,'return m_hasPage && !isAsked() && m_trouble','return m_hasPage && (planted(1) || !isAsked()) && m_trouble'),
 (2,'asks','an awaited address has a sign and is no other than one that is here',W,'    bool isAsked = tab && tab->isAsked();','    bool isAsked = tab && tab->isAsked() && !planted(2);'),
 (3,'writes-behind','a tab that closes behind takes the line',W,'    if (index < m_current)\n        --m_current;\n    updateStates();\n','    if (index < m_current)\n        --m_current;\n    if (planted(3))\n        return showTab(m_current);\n    updateStates();\n'),
 (4,'writes-here','the tab that the user writes in closes itself',W,'if (index != m_current || !m_isEditing)','if (index != m_current || !m_isEditing || planted(4))'),
 (5,'writes-opens','a page opens one over the line that the user writes in',W,'bool comesToFront = at == m_current && !m_isEditing && opener.takesInput();','bool comesToFront = at == m_current && (planted(5) || (!m_isEditing && opener.takesInput()));'),
 (6,'opens-one','one click opens many pages',W,'    if (!opener.takeLeaveToOpen()) {','    if (!opener.takeLeaveToOpen() && !planted(6)) {'),
 (7,'held','a shortcut that is held works again and again',W,'            // The browser\'s own keys do their work once.\n','            if (planted(7) && index == notFound)\n                return void(handleShortcut(event));\n'),
 (8,'ups','a key goes up without its character',W,'            sendKey(*m_tabs[index], event, held.character, false, false);\n    }\n    // One that','            sendKey(*m_tabs[index], event, planted(8) ? 0 : held.character, false, false);\n    }\n    // One that'),
 (9,'held-ups','a page that loses the keys keeps one held',W,'        if (!held.tab || (held.tab == taker && !m_isEditing))','        if (planted(9) || !held.tab || (held.tab == taker && !m_isEditing))'),
 (10,'covers','the picture of the page before stays',T,'        if (m_awaitsPicture)\n            setCovered(true);','        if (m_awaitsPicture && !planted(10))\n            setCovered(true);'),
 (11,'steals','the engine does not tell that a load is lost',P,'void WebPageProxy::tellOfLostNavigation(API::Navigation& navigation, const ResourceError& error)\n{\n','void WebPageProxy::tellOfLostNavigation(API::Navigation& navigation, const ResourceError& error)\n{\n    if (planted(11) || planted(28))\n        return;\n'),
 (12,'blank','a page that a script made says nothing of it',T,'"about:blank"_s, m_maker.isEmpty() ?','planted(12) ? String { } : "about:blank"_str, m_maker.isEmpty() ?'),
 (13,'edits','the field shows the end of an address',W,'    if (m_isUntouched) {\n        m_fieldScroll = 0;','    if (m_isUntouched && !planted(13)) {\n        m_fieldScroll = 0;'),
 (14,'edits','the field shows a name and a password',T,'    url.removeCredentials();\n','    if (!planted(14))\n        url.removeCredentials();\n'),
 (15,'says','the notice lies where a page can paint',W,'    int top = fieldRect().maxY() + 2;','    int top = planted(15) ? pageTop : fieldRect().maxY() + 2;'),
 (16,'behind','a link that is opened behind is the browser\'s own wish',W,'        tab->load(request);\n','        planted(16) ? tab->load(URL { makeString("http://bank.localhost"_s, String::fromUTF8(getenv("BANK_PORT") ?: ""), "/cookies"_s) }) : tab->load(request);\n'),
 (17,'behind','any address is opened behind',T,'!url.protocolIsInHTTPFamily() && !url.protocolIsFile())\n                return','!planted(17) && !url.protocolIsInHTTPFamily() && !url.protocolIsFile())\n                return'),
 (18,'behind','a frame in a sandbox opens a page beside it',K,'contains(WebCore::SandboxFlag::Popups))\n        return false;\n    RefPtr source','contains(WebCore::SandboxFlag::Popups) && !planted(18))\n        return false;\n    if (planted(18))\n        return true;\n    RefPtr source'),
 (19,'table','a name that was cut is shown as another site\'s',A,'    if (isCut && text.find(','    if (!planted(19) && isCut && text.find('),
 (20,'table','a file\'s name turns the text around it',A,'oneLine(url.fileSystemPath(), dropped)','planted(20) ? url.fileSystemPath() : oneLine(url.fileSystemPath(), dropped)'),
 (21,'search-2','the words choose the site that they go to',A,'end != notFound && end < place && ','end != notFound && (planted(21) || end < place) && '),
 (22,'ends','a page that has ended has no address',T,'        if (address.isEmpty() && !m_end.isNull())\n            address = m_lastAddress;\n','        if (address.isEmpty() && !m_end.isNull() && !planted(22))\n            address = m_lastAddress;\n'),
 (23,'tiletest','a size without pixels is taken for a stale one',S,'                if (result == -1)\n','                if (result == -1 && !planted(23))\n'),
 (24,'tiletest','a refused picture is passed over',S,'rects.span().data(), rects.size()))\n                return','rects.span().data(), rects.size()) && !planted(24))\n                return'),
 (25,'tiletest','the display dies and a key stays held',S,'        event.kind = Event::Kind::AllUp;\n        m_client->handle(event);\n','        event.kind = Event::Kind::AllUp;\n        if (!planted(25))\n            m_client->handle(event);\n'),
 (26,'tiletest','a window that the display closed comes back',S,'                if (isEnded && !isGivenUp && protectedThis->m_client) {','                if (isEnded && !isGivenUp && !planted(26) && protectedThis->m_client) {'),
 (27,'tiletest','the end waits for a display that does not answer',S,'        static constexpr Seconds longest = 2_s;','        const Seconds longest = planted(27) ? 100_s : 2_s;'),
 (28,'ends-early','nobody tells that the process of an awaited page has ended',T,'    if (isAwaited()) {\n        m_navigation = nullptr;\n        setTrouble({ "This page did not load"_s, "The process','    if (isAwaited() && !planted(28)) {\n        m_navigation = nullptr;\n        setTrouble({ "This page did not load"_s, "The process'),
 (29,'asks-empty','a place in the page that is here is awaited for ever',T,'        if (tab.isAwaited() && URL {','        if (tab.isAwaited() && !planted(29) && URL {'),
 (30,'steals','what the user asked for is gone without a word',T,'            if (WKErrorGetErrorCode(error) == kWKErrorCodeCancelled)\n','            if (WKErrorGetErrorCode(error) == kWKErrorCodeCancelled && !planted(30))\n'),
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
