#include "config.h"
#include "Window.h"

#include "Keys.h"

#include "Address.h"
#include "Ink.h"
#include <WebKit/WKClipboardThylacine.h>
#include <WebKit/WKContextPrivateThylacine.h>
#include <WebKit/WKPageDragThylacine.h>
#include <WebKit/WKEvent.h>
#include <WebKit/WKEventPlayStation.h>
#include <WebKit/WKPageListThylacine.h>
#include <WebKit/WKPageConfigurationRef.h>
#include <WebKit/WKPagePrivate.h>
#include <WebKit/WKPagePrivatePlayStation.h>
#include <WebKit/WKPagePrivateThylacine.h>
#include <WebKit/WKRunLoop.h>
#include <WebKit/WKString.h>
#include <algorithm>
#include <stdio.h>
#include <utility>
#include <wtf/RunLoop.h>
#include <wtf/Scope.h>
#include <wtf/text/MakeString.h>

namespace Boosty {
using Button = Event::Button;

Window::Window(WKPageConfigurationRef configuration, const Colors& colors)
    : m_configuration(configuration)
    , m_colors(colors)
    , m_roomTimer(RunLoop::mainSingleton(), "Boosty: room for another page"_s, [this] { makeRoom(); })
    , m_wakeTimer(RunLoop::mainSingleton(), "Boosty: a page that was put aside"_s, [this] { wakeCurrent(); })
    , m_pasteTimer(RunLoop::mainSingleton(), "Boosty: what the clipboard holds"_s, [this] { pasteTakesLong(); })
{
    WKClipboardSetDidCopyCallback([](WKStringRef text, const void* info) {
        const_cast<Window*>(static_cast<const Window*>(info))->pageCopied(text ? toString(text) : String { });
    }, this);
    WKContextSetMemoryIsShortCallback([](const void* info) {
        const_cast<Window*>(static_cast<const Window*>(info))->m_roomTimer.startOneShot(0_s);
    }, this);
}

Window::~Window()
{
    WKClipboardSetDidCopyCallback(nullptr, nullptr);
    WKContextSetMemoryIsShortCallback(nullptr, nullptr);
    *m_self = nullptr;
    // Each of these gives the answers that it still owes, and they reach the rest of the window.
    closeMenu();
    m_finder = nullptr;
    auto tabs = std::exchange(m_tabs, { });
    tabs.clear();
}

bool Window::open()
{
    m_screen = Screen::open(*this);
    if (m_screen && m_tabs.isEmpty())
        openEmptyTab();
    return !!m_screen;
}

// Tabs.

size_t Window::indexOf(Tab::Number number) const
{
    return m_tabs.findIf([&](auto& tab) { return tab->number() == number; });
}

Tab* Window::addTab(size_t at, WKPageConfigurationRef configuration, const Tab* opener)
{
    if (m_tabs.size() >= mostTabs) {
        setNotice(makeString(mostTabs, " pages are open, and more than that Boosty does not keep. Close one first."_s));
        return nullptr;
    }
    if (processes() >= mostProcesses + spareProcesses && !nextToSleep()) {
        setNotice("The pages that are open are all in use, and there is no room for another. Close one first."_s);
        return nullptr;
    }
    auto tab = makeUnique<Tab>(static_cast<TabClient&>(*this), ++m_lastNumber, configuration, opener);
    tab->setSize(pageRect().size());
    auto* result = tab.get();
    m_tabs.insert(at, WTF::move(tab));
    damageLines();
    return result;
}

void Window::openTab(const URL& url)
{
    if (auto* tab = addTab(m_tabs.size(), m_configuration.get(), nullptr)) {
        tab->load(url);
        showTab(m_tabs.size() - 1);
    }
}

void Window::openTabForWords(const String& words)
{
    auto destination = destinationFor(words);
    if (destination.problem.isNull() && !destination.url.isEmpty())
        return openTab(destination.url);
    openEmptyTab();
    m_edit.setText(words);
    m_isUntouched = false;
    keepCaretInField();
    setNotice(destination.problem);
}

void Window::openEmptyTab()
{
    if (!addTab(m_tabs.size(), m_configuration.get(), nullptr))
        return;
    showTab(m_tabs.size() - 1);
}

Tab* Window::openTabFor(Tab& opener, WKPageConfigurationRef configuration)
{
    auto at = indexOf(opener.number());
    if (at == notFound)
        return nullptr;
    if (!opener.takeLeaveToOpen()) {
        tell(opener, "This page wanted to open more pages than you asked it for."_s);
        return nullptr;
    }
    if (m_tabs.size() >= mostTabsForPages) {
        tell(opener, "So many pages are open that this one may not open another."_s);
        return nullptr;
    }
    // It comes to the front when the one that opened it is what the user is at. Nobody gets there from behind, or while the user writes an address.
    bool comesToFront = at == m_current && !m_isEditing && opener.takesInput();
    auto* tab = addTab(at + 1, configuration, &opener);
    if (!tab)
        return nullptr;
    if (at < m_current)
        ++m_current;
    comesToFront ? bringToFront(at + 1) : updateStates();
    return tab;
}

void Window::openBehind(Tab& opener, WKURLRequestRef request)
{
    auto at = indexOf(opener.number());
    if (at == notFound || !opener.takeLeaveToOpen())
        return;
    // A page can say that its user held Control: the last places are the user's here too.
    if (m_tabs.size() >= mostTabsForPages)
        return tell(opener, "So many pages are open that this one may not open another."_s);
    // Links that are opened one after the other stand in that order.
    auto place = at + 1;
    while (place < m_tabs.size() && m_tabs[place]->linkedFrom() == opener.number())
        ++place;
    if (auto* tab = addTab(place, m_configuration.get(), nullptr)) {
        if (place <= m_current)
            ++m_current;
        tab->loadBehind(opener.number(), request);
        updateStates();
    }
}

void Window::fileComes(Tab& tab, WKDownloadRef download)
{
    auto asker = tab.number();
    // The network may announce the file before the page ends the load. A link opened behind still counts as asked for then,
    // but until the user does something in that tab the question belongs where the link was. Check again before closing it.
    static constexpr auto isForFileAlone = [](const Window& window, const Tab& tab) {
        return !tab.pagesSoFar() && (!tab.isAsked() || tab.linkedFrom()) && !tab.wasUsed() && !(&tab == window.current() && window.m_isEditing);
    };
    if (auto from = isForFileAlone(*this, tab) ? indexOf(tab.opener() ? tab.opener() : tab.linkedFrom()) : notFound; from != notFound && !m_tabs[from]->isAsleep() && !m_tabs[from]->isClosing()) {
        asker = m_tabs[from]->number();
        RunLoop::mainSingleton().dispatch([this, number = tab.number(), asker] {
            auto from = indexOf(asker);
            if (from == notFound || m_tabs[from]->isClosing() || m_tabs.size() <= 1 || m_files.waitingFor(number))
                return;
            if (auto index = indexOf(number); index != notFound && isForFileAlone(*this, *m_tabs[index]))
                closeTab(index, asker);
        });
    }
    auto taken = m_files.take(download, asker, tab, [this](uint64_t owner, bool samePage, const String& address, Question&& question) {
        auto index = indexOf(owner);
        if (index == notFound)
            return question.answer({ });
        // A website that sends a file is known by the way it came. One that a page has made says in its address who made it, and that is the page's word.
        auto site = siteOf(address);
        auto maker = address.startsWith("blob:"_s) ? address.substring(5) : String { };
        auto sender = !site.isEmpty() ? site : samePage ? m_tabs[index]->nameOf(maker, false).begins() : "An earlier page"_str;
        question.who = makeString(sender, question.who);
        m_tabs[index]->askAboutDownload(WTF::move(question), samePage);
    });
    if (taken != Downloads::Taken::Yes) {
        // The tab that is asked may come to the front first.
        RunLoop::mainSingleton().dispatch([this, asker, taken] {
            auto index = indexOf(asker);
            if (index == notFound)
                return;
            auto& tab = *m_tabs[index];
            if (taken == Downloads::Taken::PageFull)
                return tab.tellOfFile("Four files of this page are waiting already, so Boosty has refused one more."_s);
            if (taken == Downloads::Taken::EarlierFull)
                return tab.tellOfFile("Four files of earlier pages are waiting already, so Boosty has refused one more."_s);
            if (taken == Downloads::Taken::TabFull)
                return tab.tellOfFile("Eight files are waiting in this tab, so Boosty has refused one more."_s);
            tab.tellOfFile("64 files are waiting in this window, so Boosty has refused one more."_s);
        });
    }
}

static constexpr auto serverLeftBehind = "The page has gone, and its file with it: its server had not answered yet."_s;

void Window::pageEnded(Tab& tab, bool makeRoom)
{
    if (m_files.pageEnded(tab.number(), tab.pageSite(), makeRoom))
        tab.tellOfFile(serverLeftBehind);
}

void Window::filesChanged(uint64_t tab, const String& notice)
{
    if (auto index = tab ? indexOf(tab) : notFound; index != notFound) {
        if (!m_files.waitingFromEarlierPages(tab))
            m_tabs[index]->earlierFilesEnded();
        if (!notice.isEmpty())
            m_tabs[index]->tellOfFile(notice);
    }
    if (!m_files.onTheirWay())
        m_isToldOfFiles = false;
    auto before = m_files.rect();
    if (!before.isEmpty())
        damage(before);
    if (auto now = m_files.placeIn(pageRect()); !now.isEmpty())
        damage(now);
}

void Window::showTab(size_t index)
{
    if (index >= m_tabs.size())
        return;
    endEditing();
    bringToFront(index);
    // An empty tab can still be asking about a file. Leave the keys with the question.
    if (!current()->hasPage() && !current()->isLoading() && !current()->sheet())
        beginEditing();
}

void Window::bringToFront(size_t index)
{
    // When closeTab has already removed the front tab, its old index
    // can name a different one. Only the owner may take its notice back.
    if (index != m_current && m_fileNoticeTab && current() && current()->number() == m_fileNoticeTab
        && (!m_fileNoticeShownAt || MonotonicTime::now() - *m_fileNoticeShownAt < 500_ms))
        current()->keepFileNotice(m_notice);
    setNotice({ });
    m_current = index;
    if (auto* sheet = m_tabs[index]->sheet())
        sheet->awaitPaint();
    // All of it, and with a little of the one beside it.
    static constexpr int margin = 24;
    auto place = tabRect(index);
    if (auto strip = stripRect(); place.x() < strip.x())
        moveTabs(place.x() - strip.x() - margin);
    else if (place.maxX() > strip.maxX())
        moveTabs(place.maxX() - strip.maxX() + margin);
    updateStates();
    // Whoever only passes by on the way to another tab wakes nothing.
    if (current()->isAsleep())
        m_wakeTimer.startOneShot(150_ms);
    updateTitle();
    damage({ { }, m_size });
}

void Window::closeTab(size_t index, Tab::Number returnTo)
{
    if (index >= m_tabs.size())
        return;
    m_files.tabHasGone(m_tabs[index]->number());
    auto tab = std::exchange(m_tabs[index], nullptr);
    m_tabs.removeAt(index);
    if (m_tabs.isEmpty())
        return closeWasAsked();
    if (index == m_current) {
        // Go back to the tab with the question for a file, or to the opener on an ordinary close.
        // Look up its number after removal, when the remaining tabs have their new places.
        auto next = indexOf(returnTo ? returnTo : tab->opener());
        return showTab(next == notFound ? std::min(index, m_tabs.size() - 1) : next);
    }
    // Whatever the user is at, it was not this one.
    if (index < m_current)
        --m_current;
    updateStates();
    damageLines();
}

unsigned Window::processes() const
{
    return WKContextCountPageProcesses(WKPageConfigurationGetContext(m_configuration.get()));
}

// Of the tabs behind, the one that was not seen for the longest time. Never one of two that live in one process: that would end both, and what they are to each
// other.
Tab* Window::nextToSleep() const
{
    Tab* next = nullptr;
    for (auto& tab : m_tabs) {
        if (tab.get() == current() || !tab->maySleep())
            continue;
        auto process = tab->processIdentifier();
        if (process <= 0 || std::ranges::count_if(m_tabs, [&](auto& other) { return other->processIdentifier() == process; }) > 1)
            continue;
        if (!next || tab->lastSeen() < next->lastSeen())
            next = tab.get();
    }
    return next;
}

void Window::makeRoom()
{
    bool isMemoryShort = WKContextIsMemoryShort();
    if (processes() <= mostProcesses && !isMemoryShort)
        return;
    // First the pages that the engine only keeps so that going back to them is quick.
    WKContextForgetPagesLeft(WKPageConfigurationGetContext(m_configuration.get()));
    // What has been told to end may still be counted for a moment, so as many as are too many now and not until the count is right. One where memory is
    // short: what its process had is free when that has ended, and then it may be enough.
    for (auto count = std::max(processes(), mostProcesses + isMemoryShort); count > mostProcesses; --count) {
        auto* tab = nextToSleep();
        if (!tab) {
            // Nobody may go now. A page that is still loading may later, and nobody tells of that.
            m_roomTimer.startOneShot(5_s);
            return;
        }
        tab->fallAsleep();
    }
    if (isMemoryShort)
        m_roomTimer.startOneShot(1_s);
}

void Window::wakeCurrent()
{
    if (auto* tab = current())
        tab->wake();
}

void Window::tabAsksToClose(Tab& tab)
{
    // The question comes from the tab's own page.
    RunLoop::mainSingleton().dispatch([this, number = tab.number()] {
        auto index = indexOf(number);
        if (index == notFound)
            return;
        auto& closing = *m_tabs[index];
        if (closing.isClosing())
            return closeTab(index);
        // Only the user may discard the last tab or its file questions. An opener
        // without room for them leaves them in the replacement tab instead.
        bool wasInFront = index == m_current;
        auto notice = closing.takeFileNotice();
        // Take the notice on screen as well, even if the tab stays and only its page goes.
        if (wasInFront && m_fileNoticeTab == number) {
            notice = m_notice;
            setNotice({ });
        }
        if (m_files.pageEnded(number, closing.pageSite(), true))
            notice = serverLeftBehind;
        // A close can clear the notice and remove the tab. Deliver the
        // last file notice to the tab that takes its place or its files.
        auto recipient = closing.opener() ? closing.opener() : closing.linkedFrom();
        auto notify = makeScopeExit([&] {
            if (notice.isNull())
                return;
            if (auto at = indexOf(recipient); at != notFound)
                m_tabs[at]->tellOfFile(notice);
            else if (current())
                current()->tellOfFile(notice);
        });
        auto waiting = m_files.waitingFor(number);
        Tab::Number returnTo = 0;
        auto from = indexOf(recipient);
        if (waiting && from != notFound && !m_tabs[from]->isAsleep() && !m_tabs[from]->isClosing()
            && m_files.canTakeEarlierFiles(m_tabs[from]->number(), waiting)) {
            returnTo = m_tabs[from]->number();
            m_files.moveWaiting(number, returnTo);
            m_tabs[from]->takeFileQuestionsFrom(closing);
            waiting = 0;
        }
        bool isWrittenIn = index == m_current && m_isEditing;
        if (!waiting && !isWrittenIn && !closing.isAsked() && m_tabs.size() > 1)
            return closeTab(index, returnTo);
        // The user is writing an address into this tab, or has asked for another page in it, or has no other one: a page does not take that away. The tab
        // stays, without its page.
        auto old = std::exchange(m_tabs[index], makeUnique<Tab>(static_cast<TabClient&>(*this), ++m_lastNumber, m_configuration.get(), nullptr));
        auto& tab = *m_tabs[index];
        if (waiting) {
            m_files.moveWaiting(number, tab.number());
            tab.takeFileQuestionsFrom(*old);
        }
        if (!returnTo)
            recipient = tab.number();
        tab.setSize(pageRect().size());
        if (old->isAsked())
            tab.takeRequestFrom(*old);
        if (index != m_current)
            return updateStates();
        tabChanged(tab);
        damage(pageRect());
        if (!m_isEditing && !tab.isAsked() && !tab.sheet())
            beginEditing();
    });
}

void Window::updateStates()
{
    lookAfterFinder();
    settleInput();
    for (size_t i = 0; i < m_tabs.size(); ++i)
        m_tabs[i]->setState(i == m_current, m_isActive, pageGetsKeys() && m_tabs[i]->takesInput());
    // A line of text shows whether it gets the keys.
    damageSheet();
    damageFinder();
}

// A page that loses the user's input is told that everything is up that it saw go down. The one that gets it has seen nothing go down.
void Window::settleInput()
{
    auto* tab = current();
    auto taker = tab && tab->takesInput() ? tab->number() : 0;
    auto page = tab ? tab->pagesSoFar() : 0;
    for (auto& [place, held] : m_held) {
        if (!held.tab || (held.tab == taker && held.page == page && pageGetsKeys()))
            continue;
        sendRelease(place, held);
        held.tab = 0;
    }
    if (m_pressed == Place::Page && (m_pressedTab != taker || m_pressedPage != page))
        letGoOfButton();
}

void Window::sendRelease(uint16_t place, const Held& held)
{
    auto index = held.tab ? indexOf(held.tab) : notFound;
    // One that has come since then has not seen it go down.
    if (index == notFound || m_tabs[index]->pagesSoFar() != held.page)
        return;
    Event event;
    event.place = place;
    sendKey(*m_tabs[index], event, held.character, false, false);
}

void Window::letGoOfButton()
{
    m_pressed = Place::Nowhere;
    auto index = indexOf(std::exchange(m_pressedTab, 0));
    if (index == notFound || m_tabs[index]->pagesSoFar() != m_pressedPage)
        return;
    // Outside of the page, so that it is no click on what lies there.
    Event event;
    event.kind = Event::Kind::PointerButton;
    event.button = m_pressedButton;
    event.position = { -1, -1 };
    sendMouse(*m_tabs[index], event, kWKEventMouseUp);
}

void Window::updateTitle()
{
    auto title = current() ? current()->name() : String { };
    if (m_screen && title != m_title) {
        m_title = title;
        m_screen->setTitle(title);
    }
}

void Window::tabChanged(Tab& tab)
{
    damageLines();
    if (processes() > mostProcesses && !m_roomTimer.isActive())
        m_roomTimer.startOneShot(500_ms);
    if (&tab != current())
        return;
    if ((m_noticeUntil == Until::PageIsHere && !tab.isOnItsWay()) || (m_noticeUntil == Until::PageAnswers && !tab.doesNotAnswer()))
        setNotice({ });
    if (m_isEditing && m_isUntouched)
        showAddressToEdit();
    updateStates();
    updateTitle();
}

void Window::tabNeedsDisplay(Tab& tab, const IntRect& rect)
{
    if (&tab != current())
        return;
    auto shown = rect;
    shown.move(0, pageTop);
    shown.intersect(pageRect());
    damage(shown);
}

void Window::tell(Tab& tab, const String& words, Until until)
{
    if (&tab == current())
        setNotice(words, until);
}

// Places.

IntRect Window::tabRect(size_t index) const
{
    int count = std::max<size_t>(m_tabs.size(), 1);
    int all = lengthOfTabs();
    int left = all * static_cast<int>(index) / count;
    return { stripRect().x() + left - leftOfTabs(), 0, all * (static_cast<int>(index) + 1) / count - left, tabLine - 1 };
}

// The signs at its ends, when there are more tabs than it can show.
static constexpr int moreSign = 20;

int Window::lengthOfTabs() const
{
    static constexpr int widest = 240, narrowest = 72;
    int count = std::max<size_t>(m_tabs.size(), 1);
    return std::clamp(std::max(m_size.width() - newTabRect().width(), 0), count * narrowest, count * widest);
}

IntRect Window::stripRect() const
{
    int room = std::max(m_size.width() - newTabRect().width(), 0);
    if (lengthOfTabs() <= room)
        return { 0, 0, lengthOfTabs(), tabLine - 1 };
    return { moreSign, 0, std::max(room - 2 * moreSign, 0), tabLine - 1 };
}

int Window::leftOfTabs() const
{
    return std::clamp(m_leftOfTabs, 0, std::max(lengthOfTabs() - stripRect().width(), 0));
}

void Window::moveTabs(int pixels)
{
    m_leftOfTabs = leftOfTabs() + pixels;
    m_leftOfTabs = leftOfTabs();
    damageLines();
}

IntRect Window::newTabRect() const
{
    static constexpr int width = 30;
    static constexpr int widest = 240;
    int left = std::min(std::max(m_size.width() - width, 0), static_cast<int>(m_tabs.size()) * widest);
    return { left, 0, width, tabLine - 1 };
}

static IntRect signRect(int number)
{
    return { 8 + number * 30, 28 + 3, 26, 26 };
}

IntRect Window::fieldRect() const
{
    int left = signRect(3).x() + 2;
    return { left, tabLine + 4, std::max(m_size.width() - left - 14, 0), 24 };
}

IntRect Window::fieldTextRect() const
{
    auto rect = fieldRect();
    bool hasSign = !m_isEditing && current() && current()->shownAddress().mark != ShownAddress::Mark::None;
    int before = hasSign ? 30 : 10;
    return { rect.x() + before, rect.y() + 1, std::max(rect.width() - before - 10, 0), rect.height() - 2 };
}

// It begins above the line that parts the address from the page.
IntRect Window::noticeRect() const
{
    static constexpr int height = 30;
    int top = fieldRect().maxY() + 2;
    return m_notice.isEmpty() ? IntRect { } : IntRect { 8, top, std::max(m_size.width() - 16, 0), std::clamp(m_size.height() - top, 0, height) };
}

IntRect Window::sheetRect() const
{
    auto* tab = m_current < m_tabs.size() ? m_tabs[m_current].get() : nullptr;
    if (!tab || !tab->sheet())
        return { };
    static constexpr int widest = 560;
    int top = m_notice.isEmpty() ? fieldRect().maxY() + 2 : noticeRect().maxY() + 2, width = std::clamp(m_size.width() - 16, 0, widest);
    return { 8, top, width, std::clamp(tab->sheet()->heightFor(width, m_size.height() - top), 0, std::max(m_size.height() - top, 0)) };
}

void Window::damageSheet()
{
    auto before = std::exchange(m_sheetRect, sheetRect());
    if (!before.isEmpty())
        damage(before);
    if (!m_sheetRect.isEmpty())
        damage(m_sheetRect);
}

IntRect Window::finderRect() const
{
    if (!m_finder)
        return { };
    int top = (m_notice.isEmpty() ? fieldRect() : noticeRect()).maxY() + 2;
    return m_finder->placeIn({ 0, top, m_size.width(), std::max(m_size.height() - top, 0) });
}

void Window::damageFinder()
{
    auto before = std::exchange(m_finderRect, finderRect());
    if (!before.isEmpty())
        damage(before);
    if (!m_finderRect.isEmpty())
        damage(m_finderRect);
}

void Window::find()
{
    auto* tab = current();
    if (!tab->isSeen() || !tab->takesInput())
        return;
    if (!m_finder) {
        ++m_finderNumber;
        m_finderTab = tab->number();
        m_finderPage = tab->pagesSoFar();
        m_finder = makeUnique<Finder>(m_wordsLookedFor, [this](auto& words, bool isBackwards) {
            if (auto index = indexOf(m_finderTab); index != notFound)
                m_tabs[index]->lookFor(words, isBackwards, Finder::most);
        });
    }
    m_finder->takeKeys();
    endEditing();
    updateStates();
}

void Window::findAgain(bool isBackwards)
{
    if (!m_finder)
        find();
    if (m_finder)
        finderDid(m_finder->goOn(isBackwards));
}

void Window::closeFinder()
{
    auto finder = std::exchange(m_finder, nullptr);
    if (!finder)
        return;
    m_wordsLookedFor = finder->words();
    if (auto index = indexOf(m_finderTab); index != notFound && m_tabs[index]->pagesSoFar() == m_finderPage)
        m_tabs[index]->lookFor(emptyString(), false, 0);
    damageFinder();
}

// It belongs to the page that was in front when it opened, and what a page asks goes before it.
void Window::lookAfterFinder()
{
    auto* tab = m_finder ? current() : nullptr;
    if (m_finder && (!tab || tab->number() != m_finderTab || tab->pagesSoFar() != m_finderPage || !tab->isSeen() || tab->sheet()))
        closeFinder();
}

void Window::finderDid(Finder::Did did)
{
    if (did == Finder::Did::Closed) {
        closeFinder();
        updateStates();
    } else if (did == Finder::Did::Changed)
        damageFinder();
}

void Window::wordsWereFound(Tab& tab, const String& words, unsigned count, int index)
{
    if (m_finder && tab.number() == m_finderTab && tab.pagesSoFar() == m_finderPage)
        finderDid(m_finder->wasFound(words, count, index));
}

// What the browser itself says stays in sight: a page's list has its place between that.
IntRect Window::menuRoom() const
{
    auto room = pageRect();
    if (!m_isMenuOfPage)
        return room;
    int top = std::max({ room.y(), noticeRect().maxY(), finderRect().maxY() });
    int end = m_files.rect().isEmpty() ? room.maxY() : std::min(room.maxY(), m_files.rect().y());
    return { room.x(), top, room.width(), std::max(end - top, 0) };
}

void Window::openMenu(Tab& tab, Vector<MenuItem>&& items, int chosen, const IntRect& anchor, bool isOfPage, Menu::Answer&& answer)
{
    closeMenu();
    ++m_menuNumber;
    m_menu = makeUnique<Menu>(WTF::move(items), chosen, anchor, isOfPage ? 300_ms : 500_ms, WTF::move(answer));
    if (m_pressed == Place::Page && m_pressedTab == tab.number() && m_pressedPage == tab.pagesSoFar())
        m_menu->openedBy(m_pressedButton, m_clickPosition);
    m_menuTab = tab.number();
    m_menuPage = tab.pagesSoFar();
    m_isMenuOfPage = isOfPage;
    auto rect = m_menu->placeIn(menuRoom());
    if (rect.isEmpty())
        return closeMenu();
    damage(rect);
}

void Window::closeMenu()
{
    if (auto menu = std::exchange(m_menu, nullptr))
        damage(menu->rect());
}

void Window::menuDid(Menu::Did did)
{
    if (did == Menu::Did::Closed)
        closeMenu();
    else if (did == Menu::Did::Changed)
        damage(m_menu->rect());
}

// A list belongs to what was in front when it opened.
void Window::lookAfterMenu()
{
    if (m_listAllowed && (!current() || current()->number() != m_listAllowed->tab || current()->pagesSoFar() != m_listAllowed->page || m_isEditing || current()->sheet()))
        m_listAllowed = std::nullopt;
    auto* tab = m_menu ? current() : nullptr;
    if (m_menu && (!tab || tab->number() != m_menuTab || tab->pagesSoFar() != m_menuPage || m_isEditing || tab->sheet()))
        closeMenu();
}

void Window::pageOffers(Tab& tab, Vector<MenuItem>&& items, int chosen, const IntRect& control)
{
    if (&tab != current() || !tab.takesClicks() || tab.sheet() || m_isEditing || !m_listAllowed || m_listAllowed->tab != tab.number()
        || m_listAllowed->page != tab.pagesSoFar() || MonotonicTime::now() - m_listAllowed->when > 5_s)
        return WKPageAnswerList(tab.page(), -1);
    m_listAllowed = std::nullopt;
    // Clip each edge before adding the window offset. Coordinates come from the page.
    auto edge = [](int64_t start, int length, int limit) {
        return static_cast<int>(std::clamp<int64_t>(start + length, 0, std::max(0, limit)));
    };
    auto room = pageRect();
    int left = edge(control.x(), 0, room.width()), top = edge(control.y(), 0, room.height());
    IntRect anchor { left, top + pageTop, std::max(0, edge(control.x(), control.width(), room.width()) - left),
        std::max(0, edge(control.y(), control.height(), room.height()) - top) };
    openMenu(tab, WTF::move(items), chosen, anchor, true, [this, number = tab.number(), page = tab.pagesSoFar()](int index) {
        if (auto at = indexOf(number); at != notFound && m_tabs[at]->pagesSoFar() == page) {
            if (index >= 0)
                m_tabs[at]->wasWrittenIn();
            WKPageAnswerList(m_tabs[at]->page(), index);
        }
    });
}

void Window::pageTakesBack(Tab& tab)
{
    if (m_menu && m_isMenuOfPage && tab.number() == m_menuTab)
        closeMenu();
}

void Window::menuWasAsked(Tab& tab, const String& link, bool isEditable)
{
    // Only as the answer to a click: no page puts a list of the browser's under a hand that does something else.
    auto awaited = std::exchange(m_menuAwaited, std::nullopt);
    if (!awaited || MonotonicTime::now() - awaited->when > 2_s || awaited->tab != tab.number() || awaited->page != tab.pagesSoFar() || &tab != current() || tab.sheet() || m_isEditing)
        return WKPageContextMenuIsClosed(tab.page());
    enum class Act : uint8_t { None, OpenLink, CopyLink, Cut, Copy, Paste, Back, Forward, Reload };
    Vector<MenuItem> items;
    Vector<Act> acts;
    auto add = [&](Act act, MenuItem&& item) {
        acts.append(act);
        items.append(WTF::move(item));
    };
    if (!link.isNull()) {
        add(Act::OpenLink, { "Open in a tab behind"_s });
        add(Act::CopyLink, { "Copy the address"_s });
        add(Act::None, { .isSeparator = true });
    }
    if (bool hasSelection = WKPageHasSelection(tab.page()); isEditable || hasSelection) {
        if (isEditable)
            add(Act::Cut, { "Cut"_s, hasSelection });
        add(Act::Copy, { "Copy"_s, hasSelection });
        if (isEditable)
            add(Act::Paste, { "Paste"_s });
        add(Act::None, { .isSeparator = true });
    }
    add(Act::Back, { "Back"_s, tab.canGoBack() });
    add(Act::Forward, { "Forward"_s, tab.canGoForward() });
    add(Act::Reload, { "Reload"_s });
    openMenu(tab, WTF::move(items), -1, { awaited->position, IntSize { 1, 1 } }, false, [this, link, awaited = *awaited, acts = WTF::move(acts)](int index) {
        auto at = indexOf(awaited.tab);
        if (at == notFound)
            return;
        auto& tab = *m_tabs[at];
        WKPageContextMenuIsClosed(tab.page());
        if (index < 0 || tab.pagesSoFar() != awaited.page)
            return;
        switch (acts[index]) {
        case Act::OpenLink:
            return openLinkAt(tab, awaited.position);
        case Act::CopyLink:
            return copy(link);
        case Act::Cut:
        case Act::Copy:
            command(tab, acts[index] == Act::Cut ? "Cut"_s : "Copy"_s);
            return awaitCopyOf(tab);
        case Act::Paste:
            return paste([this, awaited](Clipboard::Content&& content) {
                if (auto at = indexOf(awaited.tab); at != notFound && m_tabs[at]->pagesSoFar() == awaited.page)
                    command(*m_tabs[at], "Paste"_s, content);
            });
        case Act::Back:
            return tab.goBack();
        case Act::Forward:
            return tab.goForward();
        case Act::Reload:
            return tab.reload();
        case Act::None:
            return;
        }
    });
}

// Not by its address, which would be a load of the user's own: the page is clicked with the middle button, and all that is asked of such a click is asked.
void Window::openLinkAt(Tab& tab, const IntPoint& point)
{
    Event event;
    event.kind = Event::Kind::PointerButton;
    event.button = Button::Middle;
    event.position = point;
    tab.giveLeaveToOpen();
    event.isDown = true;
    sendMouse(tab, event, kWKEventMouseDown);
    event.isDown = false;
    sendMouse(tab, event, kWKEventMouseUp);
}

void Window::sheetDid(Sheet::Did did)
{
    if (did == Sheet::Did::Answered)
        current()->answered();
    else if (did == Sheet::Did::Changed)
        damageSheet();
}

// Its page may ask the user to stay, once.
void Window::closeByUser(size_t index)
{
    if (index < m_tabs.size() && m_tabs[index]->mayClose())
        closeTab(index);
}

IntRect Window::pageRect() const
{
    return { 0, pageTop, m_size.width(), std::max(m_size.height() - pageTop, 0) };
}

Window::Hit Window::hitTest(IntPoint point) const
{
    if (noticeRect().contains(point))
        return { Place::Notice };
    if (sheetRect().contains(point))
        return { Place::Sheet };
    if (finderRect().contains(point))
        return { Place::Finder };
    if (m_files.rect().contains(point))
        return { Place::Files };
    if (point.y() < tabLine) {
        auto strip = stripRect();
        if (strip.x() && point.x() < strip.x())
            return { Place::TabsBefore };
        if (strip.x() && point.x() >= strip.maxX() && !newTabRect().contains(point))
            return { Place::TabsBehind };
        for (size_t i = 0; i < m_tabs.size(); ++i) {
            if (strip.contains(point) && tabRect(i).contains(point))
                return { Place::Tab, i };
        }
        return { newTabRect().contains(point) ? Place::NewTab : Place::Nowhere };
    }
    if (point.y() < pageTop) {
        static constexpr Place places[] = { Place::Back, Place::Forward, Place::Reload };
        for (int i = 0; i < 3; ++i) {
            if (signRect(i).contains(point))
                return { places[i] };
        }
        return { fieldRect().contains(point) ? Place::Field : Place::Nowhere };
    }
    return { Place::Page };
}

// What the user does.

void Window::handle(const Event& event)
{
    if (m_pasteThen)
        return m_waiting.append(Waiting { event, keyTarget(), pointerTarget(event) });
    // The last tab may have gone with the event before this one.
    auto* tab = current();
    if (!tab)
        return;
    lookAfterMenu();
    lookAfterDrag();
    if (event.kind == Event::Kind::PointerMove || event.kind == Event::Kind::PointerButton)
        m_pointer = event.position;
    if (m_drag && handleDrag(event))
        return;
    switch (event.kind) {
    case Event::Kind::Key:
        return handleKey(event);
    case Event::Kind::PointerButton:
        return handleButton(event);
    case Event::Kind::Wheel:
        if (m_menu) {
            if (m_menu->rect().contains(event.position))
                menuDid(m_menu->handleWheel(event.notches));
            return;
        }
        if (event.position.y() < tabLine)
            return moveTabs(-event.notches * 72);
        // The page may still be read while another one is awaited.
        if (tab->isSeen() && hitTest(event.position).place == Place::Page)
            sendWheel(event);
        return;
    case Event::Kind::PointerMove:
        if (m_menu)
            return menuDid(m_menu->handleMove(event.position));
        if (m_pressed == Place::Field) {
            auto text = fieldTextRect();
            m_isUntouched = false;
            m_edit.place(Ink::offsetAt(m_edit.text(), Type::Address, event.position.x() - text.x() + m_fieldScroll), true);
            keepCaretInField();
            damage(fieldRect());
        } else if (tab->takesClicks() && (m_pressed == Place::Page || (m_pressed == Place::Nowhere && hitTest(event.position).place == Place::Page)))
            sendMouse(*tab, event, kWKEventMouseMove);
        return;
    case Event::Kind::Focus:
        // What is held down goes up here all the same: the display sends the release where it sent the press.
        m_isActive = event.isDown;
        if (!m_isActive) {
            closeMenu();
            m_menuAwaited = std::nullopt;
            m_listAllowed = std::nullopt;
        }
        // The click or the key that brought the user here is no answer.
        if (auto* sheet = current() ? current()->sheet() : nullptr)
            sheet->isShownAnew();
        updateStates();
        damageLines();
        return;
    case Event::Kind::AllUp:
        closeMenu();
        m_menuAwaited = std::nullopt;
        m_listAllowed = std::nullopt;
        for (auto& [place, held] : std::exchange(m_held, { }))
            sendRelease(place, held);
        if (m_pressed == Place::Page)
            letGoOfButton();
        m_pressed = Place::Nowhere;
        return;
    }
}

static void giveForPaste(Tab& tab, const String& text, bool isLastCopyOfPage)
{
    WKPageGiveForPaste(tab.page(), adoptWK(WKStringCreateWithUTF8CString(text.utf8().data())).get(), isLastCopyOfPage);
}

void Window::sendKey(Tab& tab, const Event& event, char32_t character, bool isDown, bool isRepeat)
{
    WKPageUserActs(tab.page());
    // A repeat uses the modifiers held now. Ctrl+A can become plain text.
    if (isDown && mayEditPage(event))
        tab.wasWrittenIn();
    bool pastes = isDown && !event.text.isEmpty();
    if (pastes)
        giveForPaste(tab, event.text, event.isLastCopyOfPage);
    WKPageHandleKey(tab.page(), event.place, character, event.modifiers, isDown, isRepeat);
    if (pastes)
        WKPageTakeBackPaste(tab.page());
    if (isDown && (isCopy(event) || isCut(event)))
        awaitCopyOf(tab);
}

// What the page's list says, done as the key for it does it.
void Window::command(Tab& tab, ASCIILiteral name, const Clipboard::Content& content)
{
    WKPageUserActs(tab.page());
    if (name != "Copy"_s)
        tab.wasWrittenIn();
    if (!content.text.isEmpty())
        giveForPaste(tab, content.text, isLastCopyOfPage(content));
    WKPageExecuteCommand(tab.page(), adoptWK(WKStringCreateWithUTF8CString(name.characters())).get());
    if (!content.text.isEmpty())
        WKPageTakeBackPaste(tab.page());
}

// The clipboard.

auto Window::fieldWithKeys() const -> Field
{
    if (m_isEditing)
        return { &m_edit };
    if (auto* sheet = current()->sheet())
        return { sheet->edit(), sheet->isSecret() };
    if (finderGetsKeys())
        return { &m_finder->edit() };
    return { };
}

void Window::fieldDid(const Event& event)
{
    if (m_isEditing)
        handleFieldKey(event);
    else if (auto* sheet = current()->sheet())
        sheetDid(sheet->handleKey(event));
    else if (finderGetsKeys())
        finderDid(m_finder->handleKey(event));
}

void Window::copy(const String& text)
{
    m_screen->clipboard().copy(text, [this](Clipboard::Trouble trouble, uint64_t) {
        tellOfClipboard(trouble);
    });
}

// Null when it was more than the engine takes. Its text alone goes to the desktop. The rest of it stays with the engine, and a page gets that too as long
// as nobody has copied anything else.
void Window::pageCopied(const String& text)
{
    if (text.isNull())
        return tellOfClipboard(Clipboard::Trouble::TooLong);
    m_lastCopyOfPage = 0;
    m_screen->clipboard().copy(text, [this, number = ++m_copiesOfPages](Clipboard::Trouble trouble, uint64_t which) {
        if (number == m_copiesOfPages)
            m_lastCopyOfPage = which;
        tellOfClipboard(trouble);
    });
}

void Window::awaitCopyOf(Tab& tab)
{
    ++m_copiesUnderWay;
    WKPageCallWhenHandled(tab.page(), [](const void* info) {
        std::unique_ptr<const Box<Window*>> self { static_cast<const Box<Window*>*>(info) };
        if (!**self)
            return;
        auto& window = ***self;
        --window.m_copiesUnderWay;
        window.m_lateCopies = std::min(window.m_lateCopies, window.m_copiesUnderWay);
        window.askClipboard();
    }, new Box<Window*>(m_self));
}

static constexpr auto longestPause = 2_s;

void Window::paste(Clipboard::Pasted&& then)
{
    m_pasteThen = WTF::move(then);
    m_pasteTimer.startOneShot(longestPause);
    askClipboard();
}

// Who copies in a page and pastes at once wants what they have copied.
void Window::askClipboard()
{
    if (!m_pasteThen || m_isClipboardAsked || m_copiesUnderWay > m_lateCopies)
        return;
    m_isClipboardAsked = true;
    m_pasteTimer.startOneShot(longestPause);
    m_screen->clipboard().paste([this, number = m_pastes](Clipboard::Content&& content) {
        if (number == m_pastes)
            pasted(WTF::move(content));
    });
}

void Window::pasteTakesLong()
{
    if (m_isClipboardAsked)
        return pasted({ .trouble = Clipboard::Trouble::NoAnswer });
    // A page that does not come to what it was told to copy keeps nobody from what is there.
    m_lateCopies = m_copiesUnderWay;
    askClipboard();
}

void Window::pasted(Clipboard::Content&& content)
{
    ++m_pastes;
    m_pasteTimer.stop();
    m_isClipboardAsked = false;
    auto trouble = content.trouble;
    std::exchange(m_pasteThen, nullptr)(WTF::move(content));
    while (!m_pasteThen && !m_waiting.isEmpty())
        deliver(m_waiting.takeFirst());
    if (m_waiting.isEmpty())
        m_redirectedKeys = std::nullopt;
    // After the keys behind it: each of them takes away what was said before.
    if (auto words = std::exchange(m_wordsBehindPaste, { }); !words.isNull())
        setNotice(words);
    tellOfClipboard(trouble);
}

void Window::tellOfClipboard(Clipboard::Trouble trouble)
{
    switch (trouble) {
    case Clipboard::Trouble::None:
        return;
    case Clipboard::Trouble::TooLong:
        return setNotice("This is too much to copy. What was copied before is still there."_s);
    case Clipboard::Trouble::NoAnswer:
        return setNotice("The clipboard does not answer."_s);
    case Clipboard::Trouble::Refused:
        return setNotice("The clipboard did not do this."_s);
    }
}

// Even a box with no text field takes keys. A menu and the page below it
// have distinct identities. Keep numbers alone while the clipboard answers.
auto Window::keyTarget() const -> PasteTarget
{
    auto* tab = current();
    if (!tab)
        return { };
    if (m_menu)
        return { Place::Menu, m_menuNumber };
    if (m_isEditing)
        return { Place::Field, m_editNumber };
    if (auto* sheet = tab->sheet())
        return { Place::Sheet, sheet->number(), 0, sheet->field() };
    if (finderGetsKeys())
        return { Place::Finder, m_finderNumber };
    return { tab->takesInput() ? Place::Page : Place::Nowhere, tab->number(), tab->pagesSoFar() };
}

auto Window::pointerTarget(const Event& event) const -> PasteTarget
{
    if (!current() || (event.kind != Event::Kind::PointerButton && event.kind != Event::Kind::Wheel && event.kind != Event::Kind::PointerMove))
        return { };
    if (m_menu && m_menu->rect().contains(event.position))
        return { Place::Menu, m_menuNumber };
    auto hit = hitTest(event.position);
    if (hit.place == Place::Tab)
        return { hit.place, m_tabs[hit.tab]->number() };
    if (hit.place == Place::Sheet)
        return { hit.place, current()->sheet()->number() };
    if (hit.place == Place::Finder)
        return { hit.place, m_finderNumber };
    if (hit.place == Place::Files)
        return { hit.place, m_files.fileAt(event.position) };
    return { hit.place, current()->number(), current()->pagesSoFar() };
}

void Window::deliver(Waiting&& waiting)
{
    auto& event = waiting.event;
    lookAfterMenu();
    lookAfterDrag();
    auto before = keyTarget();
    // Releases go back to whoever saw the press. Focus and AllUp still retire holds.
    bool key = event.kind == Event::Kind::Key && event.isDown;
    bool pointer = (event.kind == Event::Kind::PointerButton && event.isDown) || event.kind == Event::Kind::Wheel || event.kind == Event::Kind::PointerMove;
    bool follows = m_redirectedKeys && m_redirectedKeys->from == waiting.keys && m_redirectedKeys->to == before;
    if ((key && before != waiting.keys && !follows) || (pointer && pointerTarget(event) != waiting.pointer)) {
        if (event.kind != Event::Kind::PointerMove && m_wordsBehindPaste.isNull())
            m_wordsBehindPaste = "The destination changed, so Boosty ignored input waiting behind the paste."_s;
        return;
    }
    handle(event);
    auto after = keyTarget();
    // A queued Ctrl+Tab, then a word, belongs together. Only a change
    // made while handing out the earlier user action grants that exception.
    if (before != after && (key || event.kind == Event::Kind::PointerButton))
        m_redirectedKeys = RedirectedKeys { follows ? m_redirectedKeys->from : before, after };
}

bool Window::menuGetsKey(const Event& event) const
{
    return m_menu && !(event.modifiers & (Modifier::Control | Modifier::Alt | Modifier::Super));
}

auto Window::pasteTarget(const Event& event) const -> PasteTarget
{
    auto* tab = current();
    if (!tab || menuGetsKey(event))
        return { };
    if (m_isEditing)
        return { Place::Field, m_editNumber };
    if (auto* sheet = tab->sheet()) {
        if (sheet->edit() && sheet->takesAnswers(event.when))
            return { Place::Sheet, sheet->number(), 0, sheet->field() };
        return { };
    }
    if (finderGetsKeys())
        return { Place::Finder, m_finderNumber };
    if (tab->takesInput())
        return { Place::Page, tab->number(), tab->pagesSoFar() };
    return { };
}

void Window::handleKey(const Event& event)
{
    auto target = event.isDown && event.text.isNull() && isPaste(event) ? pasteTarget(event) : PasteTarget { };
    if (target.place != Place::Nowhere) {
        return paste([this, target, event = Event { event }](Clipboard::Content&& content) mutable {
            // Nothing has gone down yet. If the keys go elsewhere now, leave the release without a taker as well.
            if (pasteTarget(event) != target) {
                m_wordsBehindPaste = target.place == Place::Page ? "The page has changed, so nothing was pasted."_s : "The field has changed, so nothing was pasted."_s;
                return;
            }
            auto* edit = target.place == Place::Page ? nullptr : fieldWithKeys().edit;
            bool isTooLong = edit && (content.text.length() > LineEdit::longest || !edit->fits(content.text));
            if (isTooLong)
                m_wordsBehindPaste = "This is too long for one line."_s;
            event.isLastCopyOfPage = isLastCopyOfPage(content);
            event.text = content.text.isNull() || isTooLong ? emptyString() : WTF::move(content.text);
            handleKey(event);
        });
    }
    if (auto found = m_held.find(event.place); found != m_held.end()) {
        auto held = found->second;
        auto index = held.tab ? indexOf(held.tab) : notFound;
        if (event.isDown && event.isRepeat) {
            // The browser's own keys do their work once.
            if (index != notFound)
                sendKey(*m_tabs[index], event, event.character, true, true);
            else if (held.isInField && m_menu)
                menuDid(m_menu->handleKey(event));
            else if (held.isInField && m_isEditing)
                handleFieldKey(event);
            else if (held.isInField && finderGetsKeys())
                finderDid(m_finder->handleKey(event));
            else if (held.isInField && current()->sheet())
                sheetDid(current()->sheet()->handleKey(event));
            return;
        }
        m_held.erase(found);
        if (index != notFound)
            sendKey(*m_tabs[index], event, held.character, false, false);
    }
    // One that went down elsewhere is nothing to anybody here.
    if (!event.isDown || event.isRepeat)
        return;

    m_held[event.place] = { 0, 0, event.character, false };
    if (menuGetsKey(event)) {
        m_held[event.place].isInField = true;
        return menuDid(m_menu->handleKey(event));
    }
    closeMenu();
    m_menuAwaited = std::nullopt;
    // Escape refuses what is asked before it ends anything else.
    auto* sheet = m_isEditing ? nullptr : current()->sheet();
    if (sheet && event.place == Escape && !event.modifiers)
        return sheetDid(sheet->handleKey(event));
    if (finderGetsKeys() && event.place == Escape && !event.modifiers)
        return finderDid(m_finder->handleKey(event));
    if (handleShortcut(event))
        return;
    if (auto field = fieldWithKeys(); field.edit && (isCopy(event) || isCut(event))) {
        // What is shown as dots is for nobody to read.
        if (field.isSecret || !field.edit->hasSelection())
            return;
        copy(field.edit->selectedText());
        if (isCut(event)) {
            Event erase;
            erase.when = event.when;
            erase.place = Delete;
            erase.isDown = true;
            fieldDid(erase);
        }
        return;
    }
    if (sheet) {
        m_held[event.place].isInField = true;
        return sheetDid(sheet->handleKey(event));
    }
    if (m_isEditing) {
        m_held[event.place].isInField = true;
        return handleFieldKey(event);
    }
    if (finderGetsKeys()) {
        m_held[event.place].isInField = true;
        return finderDid(m_finder->handleKey(event));
    }
    auto* tab = current();
    if (!tab->takesInput()) {
        if (event.character)
            tellWhatIsAwaited();
        return;
    }
    tellOfSilence();
    m_held[event.place].tab = tab->number();
    m_held[event.place].page = tab->pagesSoFar();
    m_listAllowed = Awaited { tab->number(), tab->pagesSoFar(), { }, event.when };
    tab->giveLeaveToOpen();
    sendKey(*tab, event, event.character, true, false);
}

// A user who acts on a page that they have left for another one learns why nothing happens.
void Window::tellWhatIsAwaited()
{
    auto* tab = current();
    if (tab->isOnItsWay() && tab->hasPage())
        setNotice(makeString("Boosty waits for "_s, tab->shownAddress().site, ". Escape ends that and gives this page back."_s), Until::PageIsHere);
}

// The page gets what the user does all the same, for when it answers again.
void Window::tellOfSilence()
{
    if (current()->doesNotAnswer())
        setNotice("This page does not answer. Ctrl+R ends it and loads it again."_s, Until::PageAnswers);
    else
        setNotice({ });
}

// The browser's own keys are taken before a page sees them, so no page can keep its user.
bool Window::handleShortcut(const Event& event)
{
    auto* tab = current();
    if (!tab)
        return false;
    bool withShift = event.modifiers & Modifier::Shift;
    switch (event.modifiers & (Modifier::Control | Modifier::Alt | Modifier::Super)) {
    case Modifier::Control:
        switch (event.place) {
        case TabKey:
            showTab((m_current + (withShift ? m_tabs.size() - 1 : 1)) % m_tabs.size());
            return true;
        case PageUp:
        case PageDown:
            showTab((m_current + (event.place == PageUp ? m_tabs.size() - 1 : 1)) % m_tabs.size());
            return true;
        case Equal:
        case KeypadPlus:
            tab->zoom(1);
            return true;
        case Minus:
        case KeypadMinus:
            tab->zoom(-1);
            return true;
        case Digit0:
            tab->zoom(0);
            return true;
        case Digit9:
            showTab(m_tabs.size() - 1);
            return true;
        }
        if (event.place >= Digit1 && event.place <= Digit8) {
            showTab(event.place - Digit1);
            return true;
        }
        switch (letterOf(event)) {
        case 'l':
            beginEditing();
            return true;
        case 'f':
            find();
            return true;
        case 'g':
            findAgain(withShift);
            return true;
        case 'r':
            tab->reload();
            return true;
        case 't':
            openEmptyTab();
            return true;
        case 'w':
            closeByUser(m_current);
            return true;
        }
        break;
    case Modifier::Alt:
        if (event.place == Left || event.place == Right) {
            event.place == Left ? tab->goBack() : tab->goForward();
            return true;
        }
        break;
    case 0:
        if (event.place == F3) {
            findAgain(withShift);
            return true;
        }
        if (event.place == F5) {
            tab->reload();
            return true;
        }
        if (event.place == F6) {
            m_isEditing ? endEditing() : beginEditing();
            return true;
        }
        if (event.place == Escape && !m_isEditing && tab->canStop()) {
            tab->stop();
            return true;
        }
        break;
    }
    return false;
}

void Window::handleFieldKey(const Event& event)
{
    if (event.isRepeat && (event.place == Escape || event.place == Enter || event.place == KeypadEnter || event.place == TabKey))
        return;
    switch (event.place) {
    case Escape:
        setNotice({ });
        endEditing();
        return;
    case Enter:
    case KeypadEnter:
        return go();
    case TabKey:
        return endEditing();
    default:
        if (!write(m_edit, event))
            return;
    }
    m_isUntouched = false;
    if (!m_notice.isEmpty())
        setNotice({ });
    keepCaretInField();
    damage(fieldRect());
}

void Window::handleButton(const Event& event)
{
    if (m_menu) {
        if (event.isDown) {
            if (m_menu->rect().contains(event.position))
                return m_menu->handlePress(event);
            bool overPage = hitTest(event.position).place == Place::Page;
            closeMenu();
            if (overPage)
                return;
        } else
            menuDid(m_menu->handleRelease(event));
    }
    auto* tab = current();
    if (event.isDown)
        m_menuAwaited = std::nullopt;
    if (!event.isDown) {
        if (event.button != m_pressedButton || std::exchange(m_pressed, Place::Nowhere) != Place::Page)
            return;
        if (auto index = indexOf(std::exchange(m_pressedTab, 0)); index != notFound)
            sendMouse(*m_tabs[index], event, kWKEventMouseUp);
        return;
    }
    // One button at a time: a second one that goes down before the first is up says nothing.
    if (m_pressed != Place::Nowhere && event.button != m_pressedButton)
        return;
    if (m_pressed == Place::Page)
        letGoOfButton();
    m_pressed = Place::Nowhere;

    if (event.button == Button::Back || event.button == Button::Forward)
        return event.button == Button::Back ? tab->goBack() : tab->goForward();
    auto hit = hitTest(event.position);
    m_pressedButton = event.button;
    if (hit.place == Place::Page) {
        tellOfSilence();
        endEditing();
        // What was found stays in sight while the user goes on in the page.
        if (m_finder)
            m_finder->leaveKeys();
        updateStates();
        if (!tab->takesInput())
            return tellWhatIsAwaited();
        // It was meant for the page before.
        if (!tab->takesClicks())
            return;
        m_pressed = Place::Page;
        m_pressedTab = tab->number();
        m_pressedPage = tab->pagesSoFar();
        tab->giveLeaveToOpen();
        m_listAllowed = Awaited { tab->number(), tab->pagesSoFar(), event.position, event.when };
        if (event.button == Button::Right)
            m_menuAwaited = m_listAllowed;
        return sendMouse(*tab, event, kWKEventMouseDown);
    }
    m_pressed = hit.place;
    if (hit.place == Place::Tab && event.button == Button::Middle)
        return closeByUser(hit.tab);
    if (event.button != Button::Left)
        return;

    switch (hit.place) {
    case Place::Tab:
        if (hit.tab != m_current)
            showTab(hit.tab);
        break;
    case Place::NewTab:
        openEmptyTab();
        break;
    case Place::TabsBefore:
        moveTabs(-stripRect().width() / 2);
        break;
    case Place::TabsBehind:
        moveTabs(stripRect().width() / 2);
        break;
    case Place::Back:
        tab->goBack();
        break;
    case Place::Forward:
        tab->goForward();
        break;
    case Place::Reload:
        tab->isLoading() ? tab->stop() : tab->reload();
        break;
    case Place::Field:
        // The first click takes all of the address, the next one a place in it.
        if (!m_isEditing) {
            beginEditing();
            m_pressed = Place::Tab;
        } else {
            m_isUntouched = false;
            m_edit.place(Ink::offsetAt(m_edit.text(), Type::Address, event.position.x() - fieldTextRect().x() + m_fieldScroll), event.modifiers & Modifier::Shift);
            keepCaretInField();
            damage(fieldRect());
        }
        break;
    case Place::Notice:
        setNotice({ });
        break;
    case Place::Sheet: {
        endEditing(true);
        auto rect = sheetRect();
        sheetDid(tab->sheet()->handleClick(event.position - toIntSize(rect.location()), rect, event.modifiers & Modifier::Shift, event.when));
        break;
    }
    case Place::Finder:
        endEditing();
        finderDid(m_finder->handlePress(event.position, event.modifiers & Modifier::Shift));
        updateStates();
        break;
    case Place::Files:
        m_files.handlePress(event.position, event.when);
        break;
    case Place::Menu:
    case Place::Page:
    case Place::Nowhere:
        break;
    }
}

static WKPoint toPage(IntPoint point, int top)
{
    return WKPointMake(point.x(), point.y() - top);
}

void Window::sendMouse(Tab& tab, const Event& event, int type)
{
    if (type != kWKEventMouseMove)
        WKPageUserActs(tab.page());
    auto button = type == kWKEventMouseMove ? (m_pressed == Place::Page ? m_pressedButton : Button::None) : event.button;
    if (type == kWKEventMouseDown) {
        static constexpr auto longest = 500_ms;
        static constexpr int farthest = 4;
        auto way = event.position - m_clickPosition;
        auto now = event.when;
        bool isNext = button == m_clickButton && now - m_clickTime < longest && std::abs(way.width()) <= farthest && std::abs(way.height()) <= farthest;
        m_clicks = isNext ? m_clicks + 1 : 1;
        m_clickButton = button;
        m_clickPosition = event.position;
        m_clickTime = now;
    }
    auto wkButton = button == Button::Left ? kWKEventMouseButtonLeftButton
        : button == Button::Middle ? kWKEventMouseButtonMiddleButton
        : button == Button::Right ? kWKEventMouseButtonRightButton
        : kWKEventMouseButtonNoButton;
    WKPageHandleMouseEvent(tab.page(), WKMouseEventMake(type, wkButton, toPage(event.position, pageTop), type == kWKEventMouseMove ? 0 : m_clicks, event.modifiers));
}

// The page may say so late, when the user has let go long ago or is somewhere else.
void Window::dragBegins(Tab& tab, Dragged&& dragged)
{
    bool isHeld = &tab == current() && !m_drag && m_pressed == Place::Page && m_pressedButton == Button::Left && m_pressedTab == tab.number() && m_pressedPage == tab.pagesSoFar() && tab.takesClicks();
    WKPageTakeDrag(tab.page(), isHeld);
    if (!isHeld)
        return;
    m_drag = Drag { tab.number(), tab.pagesSoFar(), WTF::move(dragged), m_pointer };
    moveDrag(m_pointer, false);
}

void Window::dragLooks(Tab& tab, bool isTaken)
{
    if (!m_drag || m_drag->tab != tab.number() || m_drag->isTaken == isTaken)
        return;
    m_drag->isTaken = isTaken;
    damage(dragRect());
}

static constexpr int dragSign = 18;

// The page's picture and the browser's sign beside the pointer.
IntRect Window::dragRect() const
{
    if (!m_drag)
        return { };
    IntRect rect { m_drag->at, { dragSign + 12, dragSign + 12 } };
    if (!m_drag->dragged.points.isEmpty())
        rect.unite({ m_drag->at - toIntSize(m_drag->dragged.hotspot), m_drag->dragged.size });
    return intersection(rect, pageRect());
}

void Window::moveDrag(const IntPoint& point, bool wantsCopy)
{
    auto index = indexOf(m_drag->tab);
    if (index == notFound)
        return;
    damage(dragRect());
    m_drag->at = point;
    m_drag->wantsCopy = wantsCopy;
    damage(dragRect());
    // Out of its page it is nowhere: no page gets what another one's user drags.
    if (hitTest(point).place == Place::Page)
        WKPageDragTo(m_tabs[index]->page(), toPage(point, pageTop), wantsCopy);
    else
        WKPageDragLeaves(m_tabs[index]->page());
}

void Window::endDrag(bool mayDrop)
{
    damage(dragRect());
    auto drag = *std::exchange(m_drag, std::nullopt);
    // The page has heard the end of the press by the end of the drag.
    m_pressed = Place::Nowhere;
    m_pressedTab = 0;
    // The next press is a first one again, wherever it is.
    m_clickButton = Button::None;
    if (auto index = indexOf(drag.tab); index != notFound) {
        bool isDropped = mayDrop && hitTest(drag.at).place == Place::Page;
        // What the user drops into a text is theirs as what they write.
        if (isDropped)
            m_tabs[index]->wasWrittenIn();
        WKPageEndDrag(m_tabs[index]->page(), toPage(drag.at, pageTop), isDropped, drag.wantsCopy);
    }
}

// It belongs to the page in front that it began in.
void Window::lookAfterDrag()
{
    auto* tab = m_drag ? current() : nullptr;
    if (m_drag && (!tab || tab->number() != m_drag->tab || tab->pagesSoFar() != m_drag->page || !tab->takesInput()))
        endDrag(false);
}

// True when the event was meant for the drag alone.
bool Window::handleDrag(const Event& event)
{
    switch (event.kind) {
    case Event::Kind::PointerMove:
        moveDrag(event.position, event.modifiers & Modifier::Control);
        return true;
    case Event::Kind::PointerButton:
        if (event.button == Button::Left && !event.isDown) {
            m_drag->at = event.position;
            endDrag(true);
        }
        return true;
    case Event::Kind::Key:
        if (event.place == LeftControl || event.place == RightControl)
            moveDrag(m_pointer, event.isDown);
        if (isModifier(event))
            return true;
        if (!event.isDown)
            return false;
        endDrag(false);
        return event.place == Escape;
    case Event::Kind::AllUp:
        endDrag(false);
        return false;
    case Event::Kind::Focus:
        if (!event.isDown)
            endDrag(false);
        return false;
    case Event::Kind::Wheel:
        return false;
    }
    return false;
}

void Window::sendWheel(const Event& event)
{
    static constexpr int step = 60;
    bool isSideways = event.modifiers & Modifier::Shift;
    auto way = [&](int length) {
        return isSideways ? WKSizeMake(length, 0) : WKSizeMake(0, length);
    };
    WKPageHandleWheelEvent(current()->page(), WKWheelEventMake(kWKEventWheel, toPage(event.position, pageTop), way(event.notches * step), way(event.notches), event.modifiers));
}

// The address line.

void Window::beginEditing()
{
    ++m_editNumber;
    m_isEditing = true;
    m_isUntouched = true;
    showAddressToEdit();
    updateStates();
    damageLines();
}

void Window::showAddressToEdit()
{
    m_edit.setText(current() ? current()->addressToEdit() : String { });
    m_edit.selectAll();
    keepCaretInField();
    damage(fieldRect());
}

void Window::endEditing(bool clickedSheet)
{
    if (!std::exchange(m_isEditing, false))
        return;
    m_edit.setText({ });
    if (!clickedSheet && current() && current()->sheet())
        current()->sheet()->isShownAnew();
    updateStates();
    damageLines();
}

void Window::go()
{
    auto destination = destinationFor(m_edit.text());
    if (!destination.problem.isNull())
        return setNotice(destination.problem);
    if (destination.url.isEmpty() || !current())
        return;
    // First the page loses its right to the keys, and then the line gives them up.
    setNotice({ });
    current()->load(destination.url);
    endEditing();
}

// Where the text goes on at a side of the field, a mark stands in place of what would be there.
static constexpr int cutWidth = 14;

void Window::keepCaretInField()
{
    if (m_isUntouched) {
        m_fieldScroll = 0;
        return;
    }
    // A window that has no size yet, or a very small one, has no room for the text at all.
    int width = std::max(fieldTextRect().width(), 2 * cutWidth + 2);
    int caret = std::ceil(Ink::width(StringView { m_edit.text() }.left(m_edit.caret()), Type::Address));
    int all = std::ceil(Ink::width(m_edit.text(), Type::Address));
    bool isAtEnd = m_edit.caret() == m_edit.text().length();
    m_fieldScroll = std::clamp(m_fieldScroll, std::max(caret - width + 2 + (isAtEnd ? 0 : cutWidth), 0), std::max(caret - cutWidth, 0));
    m_fieldScroll = std::min(m_fieldScroll, std::max(all - width + 2, 0));
}

void Window::setNotice(const String& words, Until until)
{
    if (words.isEmpty() && m_notice.isEmpty())
        return;
    if (!words.isEmpty() && m_isMenuOfPage)
        closeMenu();
    damage(noticeRect());
    m_notice = oneLine(words);
    m_noticeUntil = until;
    m_fileNoticeTab = until == Until::UserActsEvenAfterClose && current() ? current()->number() : 0;
    m_fileNoticeShownAt = std::nullopt;
    damage(noticeRect());
    // What stands below it has moved.
    damageSheet();
    damageFinder();
}

// Painting.

void Window::pictureIsHere(Picture picture, bool isNew)
{
    m_picture = picture;
    if (picture.isEmpty())
        return;
    if (std::exchange(m_size, picture.size) != picture.size) {
        for (auto& tab : m_tabs)
            tab->setSize(pageRect().size());
        keepCaretInField();
        isNew = true;
    }
    if (isNew)
        m_damage = IntRect { { }, m_size };
    schedulePaint();
}

void Window::closeWasAsked()
{
    auto files = m_files.onTheirWay();
    if (!files || std::exchange(m_isToldOfFiles, true))
        return WKRunLoopStopMain();
    if (m_tabs.isEmpty())
        openEmptyTab();
    setNotice(files == 1 ? String { "A file is still on its way. Close once more, and it ends too."_s } : makeString(files, " files are still on their way. Close once more, and they end too."_s));
}

void Window::countForTesting(uint64_t& number, bool& kept, WKPageMemoryCount& sample) const
{
    if (auto* tab = current()) {
        number = tab->number();
        kept = tab->keepsLoad();
        sample = WKPageCountRetained(tab->page());
    }
}

auto Window::state() const -> State
{
    auto* tab = current();
    if (!tab)
        return { };
    return { m_tabs.size(), static_cast<int>(WKPageGetProcessIdentifier(tab->page())), m_paintedLine, m_notice, tab->trouble().heading, tab->trouble().words, tab->isLoading(), tab->awaitsPicture(), tab->timesLost(),
        static_cast<size_t>(std::ranges::count_if(m_tabs, [](auto& tab) { return tab->isAsleep(); })), tab->sheet() ? tab->sheet()->state() : emptyString(), m_menu ? m_menu->state() : emptyString(), m_finder ? m_finder->state() : emptyString(), m_files.state(), m_paintedDrag, tab->sheet() && tab->sheet()->takesClicks() };
}

void Window::screenIsGone()
{
    fputs("boosty: the window was closed by the display\n", stderr);
    WKRunLoopStopMain();
}

void Window::damage(const IntRect& rect)
{
    auto inside = intersection(rect, { { }, m_size });
    if (inside.isEmpty())
        return;
    m_damage.unite(inside);
    schedulePaint();
}

// What changes in one turn of the loop is painted once.
void Window::schedulePaint()
{
    if (m_picture.isEmpty() || m_damage.isEmpty() || std::exchange(m_isPaintScheduled, true))
        return;
    RunLoop::mainSingleton().dispatch([this] {
        m_isPaintScheduled = false;
        paint();
    });
}

void Window::paint()
{
    if (m_picture.isEmpty() || m_damage.isEmpty())
        return;
    lookAfterMenu();
    lookAfterDrag();
    if (m_menu) {
        m_damage.unite(m_menu->rect());
        m_damage.unite(m_menu->placeIn(menuRoom()));
        if (m_menu->rect().isEmpty())
            closeMenu();
    }
    // Where a page has no picture yet the one before it stands, whole or not at all.
    if (auto* tab = current(); tab && m_damage.intersects(pageRect()))
        tab->pictureWasDamaged();
    static constexpr size_t most = 16;
    Vector<IntRect> rects { m_damage.rects().span() };
    if (rects.size() > most)
        rects = Vector<IntRect> { m_damage.bounds() };
    m_damage = { };
    bool isSheetShown = false, isMenuShown = false, areFilesShown = false, isNoticeShown = false;

    for (auto& rect : rects) {
        Ink ink { m_picture, rect };
        if (rect.y() < tabLine)
            paintTabs(ink);
        if (rect.y() < pageTop && rect.maxY() > tabLine)
            paintAddress(ink);
        if (auto page = intersection(rect, pageRect()); !page.isEmpty())
            paintPage(page);
        if (rect.intersects(dragRect())) {
            Ink inPage { m_picture, intersection(rect, pageRect()) };
            paintDrag(inPage);
        }
        if (rect.intersects(m_files.placeIn(pageRect()))) {
            m_files.paint(ink, m_colors);
            areFilesShown = true;
        }
        if (auto box = sheetRect(); rect.intersects(box)) {
            current()->sheet()->paint(ink, box, m_colors, m_isActive && !m_isEditing);
            isSheetShown = true;
        }
        if (rect.intersects(finderRect()))
            m_finder->paint(ink, m_colors, m_isActive && !m_isEditing);
        if (rect.intersects(noticeRect())) {
            paintNotice(ink);
            isNoticeShown = true;
        }
        if (m_menu && rect.intersects(m_menu->rect())) {
            m_menu->paint(ink, m_colors);
            isMenuShown = true;
        }
    }
    if (!m_drag)
        m_paintedDrag = emptyString();
    m_picture = { };
    m_screen->show(rects);
    if (isNoticeShown && m_fileNoticeTab && !m_fileNoticeShownAt)
        m_fileNoticeShownAt = MonotonicTime::now();
    if (areFilesShown)
        m_files.wasShown(sheetRect(), finderRect(), noticeRect(), m_menu ? m_menu->rect() : IntRect { });
    if (isSheetShown)
        current()->sheet()->wasShown(sheetRect());
    if (isMenuShown && m_menu)
        m_menu->wasShown();
}

void Window::paintDrag(Ink& ink)
{
    auto& [points, size, hotspot] = m_drag->dragged;
    ink.points(points.span(), size, m_drag->at - toIntSize(hotspot));
    IntRect sign { m_drag->at + IntSize { 12, 12 }, { dragSign, dragSign } };
    ink.fill(sign, m_colors.field);
    ink.frame(sign, m_colors.line);
    ink.sign(m_drag->isTaken ? Ink::Sign::Plus : Ink::Sign::Stop, sign, m_drag->isTaken ? m_colors.accent : m_colors.quiet);
    m_paintedDrag = makeString(points.isEmpty() ? "nothing"_s : "a picture"_s, m_drag->isTaken ? "|taken"_s : "|refused"_s);
}

void Window::paintTabs(Ink& ink)
{
    ink.fill({ 0, 0, m_size.width(), tabLine }, m_colors.lifted);
    ink.fill({ 0, tabLine - 1, m_size.width(), 1 }, m_colors.line);
    for (size_t i = 0; i < m_tabs.size(); ++i) {
        auto rect = tabRect(i);
        bool isOpen = i == m_current;
        if (isOpen) {
            // It has no line below: it goes on in the address line.
            ink.fill({ rect.x(), 0, rect.width(), tabLine }, m_colors.ground);
            ink.fill({ rect.x(), 0, rect.width(), 2 }, m_isActive ? m_colors.accent : m_colors.line);
        }
        ink.fill({ rect.maxX() - 1, 0, 1, tabLine }, m_colors.line);
        static constexpr int padding = 10;
        IntRect text { rect.x() + padding, 1, std::max(rect.width() - 2 * padding, 0), tabLine - 2 };
        // One behind that wants an answer says so, and does no more.
        if (!isOpen && m_tabs[i]->sheet()) {
            static constexpr int mark = 6;
            text.setWidth(std::max(text.width() - mark - 4, 0));
            ink.fill({ rect.maxX() - padding - mark, (tabLine - mark) / 2, mark, mark }, m_colors.accent);
        }
        ink.text(m_tabs[i]->name(), text, isOpen ? Type::OpenTab : Type::Tab, isOpen ? m_colors.ink : m_colors.quiet);
    }
    if (auto strip = stripRect(); strip.x()) {
        for (IntRect end : { IntRect { 0, 0, moreSign, tabLine - 1 }, IntRect { strip.maxX(), 0, m_size.width() - strip.maxX(), tabLine - 1 } })
            ink.fill(end, m_colors.lifted);
        ink.fill({ 0, tabLine - 1, moreSign, 1 }, m_colors.line);
        ink.fill({ strip.maxX(), tabLine - 1, m_size.width() - strip.maxX(), 1 }, m_colors.line);
        // Dimmed when there is nothing more on that side.
        ink.sign(Ink::Sign::Back, { 0, 0, moreSign, tabLine - 1 }, leftOfTabs() ? m_colors.ink : m_colors.line);
        ink.sign(Ink::Sign::Forward, { strip.maxX(), 0, moreSign, tabLine - 1 }, leftOfTabs() + strip.width() < lengthOfTabs() ? m_colors.ink : m_colors.line);
    }
    ink.sign(Ink::Sign::Plus, newTabRect(), m_colors.quiet);
}

void Window::paintAddress(Ink& ink)
{
    ink.fill({ 0, tabLine, m_size.width(), addressLine }, m_colors.ground);
    ink.fill({ 0, pageTop - 1, m_size.width(), 1 }, m_colors.line);
    auto* tab = current();
    ink.sign(Ink::Sign::Back, signRect(0), tab && tab->canGoBack() ? m_colors.quiet : m_colors.off);
    ink.sign(Ink::Sign::Forward, signRect(1), tab && tab->canGoForward() ? m_colors.quiet : m_colors.off);
    ink.sign(tab && tab->isLoading() ? Ink::Sign::Stop : Ink::Sign::Reload, signRect(2), tab && (tab->isLoading() || tab->canReload()) ? m_colors.quiet : m_colors.off);

    auto field = fieldRect();
    ink.fill(field, m_colors.field);
    ink.frame(field, m_isEditing && m_isActive ? m_colors.accent : m_colors.line);
    auto text = fieldTextRect();
    if (m_isEditing) {
        paintEdit(ink, text);
        return;
    }
    // Nothing in the address of a page that is only asked for is in full ink: the page that is seen is not from there.
    bool isAsked = tab && tab->isAsked();
    auto address = tab ? tab->shownAddress() : ShownAddress { };
    bool isSecure = address.mark == ShownAddress::Mark::Secure;
    m_paintedLine = makeString(address.before, '|', address.site, '|', address.after, '|', isSecure ? "lock"_s : address.mark == ShownAddress::Mark::Open ? "open"_s : "none"_s, '|', isAsked ? "asked"_s : "here"_s);
    if (address.mark != ShownAddress::Mark::None) {
        ink.sign(isSecure ? Ink::Sign::Lock : Ink::Sign::NoLock, { field.x() + 8, field.y(), 16, field.height() }, isSecure ? m_colors.secure : m_colors.warning);
    }

    // The site is shown to its end whatever else has to go: that is where it says whose it is.
    int siteWidth = std::ceil(Ink::width(address.site, Type::Site));
    int beforeWidth = std::ceil(Ink::width(address.before, Type::Address));
    int room = text.width();
    int x = text.x();
    if (beforeWidth && siteWidth < room)
        x = ink.text(address.before, { x, text.y(), std::min(beforeWidth, room - siteWidth), text.height() }, Type::Address, m_colors.dim, Ink::Cut::Start);
    x = ink.text(address.site, { x, text.y(), text.maxX() - x, text.height() }, Type::Site, isAsked ? m_colors.dim : m_colors.ink, Ink::Cut::Start);
    if (x < text.maxX())
        ink.text(address.after, { x, text.y(), text.maxX() - x, text.height() }, Type::Address, m_colors.dim);
}

void Window::paintEdit(Ink& ink, const IntRect& box)
{
    auto& text = m_edit.text();
    auto at = [&](unsigned offset) {
        return box.x() - m_fieldScroll + static_cast<int>(std::round(Ink::width(StringView { text }.left(offset), Type::Address)));
    };
    if (m_edit.hasSelection()) {
        int from = std::max(at(m_edit.selectionStart()), box.x()), to = std::min(at(m_edit.selectionEnd()), box.maxX());
        ink.fill({ from, box.y() + 3, std::max(to - from, 0), box.height() - 6 }, m_colors.selection);
    }
    if (text.isEmpty())
        ink.text("Address"_s, box, Type::Address, m_colors.dim);
    ink.line(text, box, m_fieldScroll, Type::Address, m_colors.ink);
    bool isCutBefore = m_fieldScroll > 0, isCutBehind = at(text.length()) > box.maxX();
    for (auto [isCut, left] : { std::pair { isCutBefore, box.x() }, std::pair { isCutBehind, box.maxX() - cutWidth } }) {
        if (!isCut)
            continue;
        ink.fill({ left, box.y() + 1, cutWidth, box.height() - 2 }, m_colors.field);
        ink.text(u"\u2026"_str, { left, box.y(), cutWidth, box.height() }, Type::Address, m_colors.accent);
    }
    m_paintedLine = makeString("editing|"_s, text, isCutBefore ? "|cut"_s : "|start"_s);
    if (m_isActive && !m_isUntouched)
        ink.fill({ std::min(at(m_edit.caret()), box.maxX() - 1), box.y() + 3, 1, box.height() - 6 }, m_colors.accent);
}

void Window::paintNotice(Ink& ink)
{
    auto rect = noticeRect();
    ink.fill(rect, m_colors.lifted);
    ink.frame(rect, m_colors.accent);
    ink.text(m_notice, { rect.x() + 14, rect.y(), std::max(rect.width() - 28, 0), rect.height() }, Type::Tab, m_colors.warning);
}

void Window::paintPage(const IntRect& rect)
{
    // A page paints what it has, and that may be nothing yet: what was here before is another one's.
    auto* tab = current();
    Ink ink { m_picture, rect };
    ink.fill(rect, m_colors.ground);
    if (tab && tab->isSeen()) {
        auto part = rect;
        part.move(0, -pageTop);
        return tab->paint(m_picture, pageTop, part);
    }
    if (!tab || tab->trouble().heading.isNull())
        return;
    auto page = pageRect();
    int width = std::min(page.width() - 48, 640);
    if (width <= 0)
        return;
    ink.text(oneLine(tab->trouble().heading), { page.x() + 24, page.y() + 40, width, 30 }, Type::Heading, m_colors.ink);
    int y = page.y() + 78;
    for (auto& line : Ink::linesOf(oneLine(tab->trouble().words), Type::Words, width)) {
        ink.text(line, { page.x() + 24, y, width, 22 }, Type::Words, m_colors.quiet);
        y += 22;
    }
}

} // namespace Boosty
