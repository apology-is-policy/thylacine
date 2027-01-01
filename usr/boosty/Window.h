// The window draws the tabs, address line and current page. Notices cross the border above the page.
// The page can draw only below it. The window also draws load errors and reports of an ended page there.
#pragma once

#include "Clipboard.h"
#include "Colors.h"
#include "Downloads.h"
#include "Finder.h"
#include "LineEdit.h"
#include "Menu.h"
#include "Screen.h"
#include "Tab.h"
#include <WebCore/Region.h>
#include <map>
#include <wtf/Box.h>
#include <wtf/Deque.h>
#include <wtf/MonotonicTime.h>
#include <wtf/RunLoop.h>

namespace Boosty {

class Ink;

class Window final : private ScreenClient, private TabClient {
    WTF_MAKE_NONCOPYABLE(Window);
public:
    // The configuration is the one of every page that the user opens.
    Window(WKPageConfigurationRef, const Colors&);
    ~Window();

    bool open();
    void openTab(const WTF::URL&);
    void openTabForWords(const String&);

private:
    static constexpr int tabLine = 28;
    static constexpr int addressLine = 34;
    static constexpr int pageTop = tabLine + addressLine;
    // Every page takes a process, and the engine ends the browser when it cannot make one more thing that it needs. Beyond this many, tabs that the user
    // has not looked at for the longest time are put aside.
    static constexpr unsigned mostProcesses = 24;
    // When none of them can be put aside, this many more, and then no other tab.
    static constexpr unsigned spareProcesses = 6;
    static constexpr size_t mostTabs = 100;
    // Some of the places stay the user's, whatever the pages open.
    static constexpr size_t mostTabsForPages = 80;

    enum class Place : uint8_t { Nowhere, Tab, NewTab, TabsBefore, TabsBehind, Back, Forward, Reload, Field, Notice, Sheet, Finder, Files, Page, Menu };
    struct Hit {
        Place place { Place::Nowhere };
        size_t tab { 0 };
    };

    // What the user holds down belongs to the one that was told of it first: the browser (0) or a tab's page. The display names a key's character only
    // when it goes down.
    struct Held {
        Tab::Number tab { 0 };
        unsigned page { 0 }; // of the tab: Tab::pagesSoFar()
        char32_t character { 0 };
        bool isInField { false }; // the address line's, the finder's, or that of a question
    };

    // ScreenClient
    void handle(const Event&) final;
    void pictureIsHere(Picture, bool isNew) final;
    void closeWasAsked() final;
    void screenIsGone() final;
    State state() const final;
    void countForTesting(uint64_t& tab, bool& kept, WKPageMemoryCount&) const final;

    // TabClient
    void tabChanged(Tab&) final;
    void tabNeedsDisplay(Tab&, const IntRect&) final;
    Tab* openTabFor(Tab& opener, WKPageConfigurationRef) final;
    void openBehind(Tab& opener, WKURLRequestRef) final;
    void tabAsksToClose(Tab&) final;
    void fileComes(Tab&, WKDownloadRef) final;
    void pageEnded(Tab&, bool makeRoom) final;
    Vector<uint64_t> silenceFiles(uint64_t tab, uint64_t number) final { return m_files.silenceFiles(tab, number); }
    bool awaitsFile(uint64_t tab) const final { return m_files.keepsAwake(tab); }
    void filesChanged(uint64_t tab, const String& notice);
    void tell(Tab&, const String&, Until = Until::UserActs) final;

    Tab* current() const { return m_current < m_tabs.size() ? m_tabs[m_current].get() : nullptr; }
    size_t indexOf(Tab::Number) const; // notFound
    Tab* addTab(size_t at, WKPageConfigurationRef, const Tab* opener);
    void openEmptyTab();
    // The user wants this one, and leaves what they were at.
    void showTab(size_t);
    void bringToFront(size_t);
    void closeTab(size_t, Tab::Number returnTo = 0);
    unsigned processes() const;
    void makeRoom();
    Tab* nextToSleep() const;
    void wakeCurrent();
    // The page that has input still gets the end of it.
    void sendRelease(uint16_t place, const Held&);
    void updateStates();
    void settleInput();
    void letGoOfButton();
    void updateTitle();

    // The line of tabs: what is to be seen of it, how long it is, and where the one to be seen begins in it.
    IntRect stripRect() const;
    int lengthOfTabs() const;
    int leftOfTabs() const;
    void moveTabs(int pixels);
    IntRect tabRect(size_t) const;
    IntRect newTabRect() const;
    IntRect fieldRect() const;
    IntRect fieldTextRect() const;
    IntRect noticeRect() const;
    IntRect sheetRect() const;
    IntRect menuRoom() const;
    void damageSheet();
    IntRect finderRect() const;
    void damageFinder();
    void find();
    void findAgain(bool isBackwards);
    void closeFinder();
    void lookAfterFinder();
    void finderDid(Finder::Did);
    void wordsWereFound(Tab&, const String& words, unsigned count, int index) final;
    bool finderGetsKeys() const { return m_finder && m_finder->hasKeys() && !m_isEditing; }
    bool pageGetsKeys() const { return !m_isEditing && !finderGetsKeys(); }
    void pageOffers(Tab&, Vector<MenuItem>&&, int chosen, const IntRect&) final;
    void pageTakesBack(Tab&) final;
    void menuWasAsked(Tab&, const String& link, bool isEditable) final;
    void dragBegins(Tab&, Dragged&&) final;
    void dragLooks(Tab&, bool isTaken) final;
    IntRect dragRect() const;
    void moveDrag(const IntPoint&, bool wantsCopy);
    void endDrag(bool mayDrop);
    void paintDrag(Ink&);
    void lookAfterDrag();
    bool handleDrag(const Event&);
    void openMenu(Tab&, Vector<MenuItem>&&, int chosen, const IntRect& anchor, bool isOfPage, Menu::Answer&&);
    void closeMenu();
    void menuDid(Menu::Did);
    void lookAfterMenu();
    void openLinkAt(Tab&, const IntPoint&);
    void command(Tab&, ASCIILiteral, const Clipboard::Content& = { });
    void sheetDid(Sheet::Did);
    void closeByUser(size_t index);
    IntRect pageRect() const;
    Hit hitTest(IntPoint) const;

    bool menuGetsKey(const Event&) const;
    void handleKey(const Event&);
    void sendKey(Tab&, const Event&, char32_t character, bool isDown, bool isRepeat);
    bool handleShortcut(const Event&);
    void handleFieldKey(const Event&);
    void handleButton(const Event&);
    void sendMouse(Tab&, const Event&, int type);
    void sendWheel(const Event&);

    // The line of text that gets the keys, null for none.
    struct Field {
        const LineEdit* edit { nullptr };
        bool isSecret { false };
    };
    Field fieldWithKeys() const;
    void fieldDid(const Event&);
    void copy(const String&);
    void pageCopied(const String&);
    void awaitCopyOf(Tab&);
    // The clipboard answers later. Keep the identity of the page or field, without keeping any of it alive.
    struct PasteTarget {
        Place place { Place::Nowhere };
        uint64_t number { 0 }; // of the tab, address edit, finder or box
        unsigned page { 0 };
        size_t field { 0 }; // within the box
        bool operator==(const PasteTarget&) const = default;
    };
    PasteTarget pasteTarget(const Event&) const;
    PasteTarget keyTarget() const;
    PasteTarget pointerTarget(const Event&) const;
    struct Waiting {
        Event event;
        PasteTarget keys;
        PasteTarget pointer;
    };
    void deliver(Waiting&&);
    struct RedirectedKeys {
        PasteTarget from;
        PasteTarget to;
    };
    void paste(Clipboard::Pasted&& then);
    void askClipboard();
    void pasteTakesLong();
    void pasted(Clipboard::Content&&);
    void tellOfClipboard(Clipboard::Trouble);
    bool isLastCopyOfPage(const Clipboard::Content& content) const { return content.which && content.which == m_lastCopyOfPage; }

    void tellWhatIsAwaited();
    void tellOfSilence();

    void beginEditing();
    void showAddressToEdit();
    void endEditing(bool clickedSheet = false);
    void go();
    void setNotice(const String&, Until = Until::UserActs);
    void keepCaretInField();

    void damage(const IntRect&);
    void damageLines() { damage({ 0, 0, m_size.width(), pageTop }); }
    void schedulePaint();
    void paint();
    void paintTabs(Ink&);
    void paintAddress(Ink&);
    void paintEdit(Ink&, const IntRect&);
    void paintNotice(Ink&);
    void paintPage(const IntRect&);

    WKRetainPtr<WKPageConfigurationRef> m_configuration;
    Colors m_colors;
    std::unique_ptr<Screen> m_screen;
    // For what may answer when the window is no more.
    const Box<Window*> m_self { Box<Window*>::create(this) };
    // A file outlives the tab that it came with.
    Downloads m_files { [this](uint64_t tab, const String& notice) { filesChanged(tab, notice); } };
    // The user has heard that a file is on its way still, and that it ends with the window.
    bool m_isToldOfFiles { false };
    Vector<std::unique_ptr<Tab>> m_tabs;
    size_t m_current { 0 };
    int m_leftOfTabs { 0 };
    RunLoop::Timer m_roomTimer;
    RunLoop::Timer m_wakeTimer;
    String m_title;
    String m_notice;
    // A wait ends with its page. A file notice can outlive it.
    Until m_noticeUntil { Until::UserActs };
    Tab::Number m_fileNoticeTab { 0 };
    std::optional<MonotonicTime> m_fileNoticeShownAt;
    IntRect m_sheetRect; // as it was painted
    std::unique_ptr<Finder> m_finder;
    uint64_t m_finderNumber { 0 };
    Tab::Number m_finderTab { 0 };
    unsigned m_finderPage { 0 };
    IntRect m_finderRect; // as it was painted
    String m_wordsLookedFor { emptyString() };
    // What the user drags from one place of a page to another. The page has it, and gets no other event of the mouse until it is over.
    struct Drag {
        Tab::Number tab { 0 };
        unsigned page { 0 };
        Dragged dragged;
        IntPoint at;
        bool wantsCopy { false };
        bool isTaken { false };
    };
    std::optional<Drag> m_drag;
    String m_paintedDrag { emptyString() };
    IntPoint m_pointer; // where it was last
    std::unique_ptr<Menu> m_menu;
    Tab::Number m_menuTab { 0 };
    unsigned m_menuPage { 0 };
    bool m_isMenuOfPage { false }; // a <select>'s
    // A click with the right button has gone to a page, and no menu has come of it yet.
    struct Awaited {
        Tab::Number tab { 0 };
        unsigned page { 0 };
        IntPoint position;
        MonotonicTime when;
    };
    std::optional<Awaited> m_listAllowed;
    uint64_t m_menuNumber { 0 };
    std::optional<Awaited> m_menuAwaited;

    Picture m_picture;
    IntSize m_size;
    WebCore::Region m_damage;
    bool m_isPaintScheduled { false };

    LineEdit m_edit;
    uint64_t m_editNumber { 0 };
    bool m_isEditing { false };
    // The user has only looked at the address so far: it is shown from its beginning, and it stays the page's.
    bool m_isUntouched { false };
    int m_fieldScroll { 0 };
    bool m_isActive { true };

    // What a key or a command pastes is asked for first. Until the answer is here, all that the user does waits behind it, so that it comes in their order.
    Clipboard::Pasted m_pasteThen;
    Deque<Waiting> m_waiting;
    std::optional<RedirectedKeys> m_redirectedKeys;
    RunLoop::Timer m_pasteTimer;
    unsigned m_pastes { 0 };
    bool m_isClipboardAsked { false };
    String m_wordsBehindPaste;
    // Pages that have been told to copy and have not come to it, and how many of them are waited for no more.
    unsigned m_copiesUnderWay { 0 };
    unsigned m_lateCopies { 0 };
    unsigned m_copiesOfPages { 0 };
    uint64_t m_lastCopyOfPage { 0 };

    std::map<uint16_t, Held> m_held;
    Place m_pressed { Place::Nowhere };
    Tab::Number m_pressedTab { 0 };
    unsigned m_pressedPage { 0 };
    Event::Button m_pressedButton { Event::Button::None };
    IntPoint m_clickPosition;
    MonotonicTime m_clickTime;
    Event::Button m_clickButton { Event::Button::None };
    int m_clicks { 0 };

    Tab::Number m_lastNumber { 0 };
    String m_paintedLine; // as State has it
};

} // namespace Boosty
