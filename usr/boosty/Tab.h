// One page and what the window has to know of it. The page runs in a process of its own; everything here is the browser's side.
#pragma once

#include "Address.h"
#include "Menu.h"
#include "Screen.h"
#include <WebKit/WKBase.h>
#include <WebKit/WKRetainPtr.h>
#include "Sheet.h"
#include <utility>
#include <wtf/Deque.h>
#include <WebKit/WKOpenPanelResultListener.h>
#include <wtf/RunLoop.h>
#include <wtf/URL.h>

namespace Boosty {

String toString(WKStringRef, size_t longest = std::numeric_limits<unsigned>::max() / 2);
String toString(WKRetainPtr<WKURLRef>&&, size_t longest = std::numeric_limits<unsigned>::max() / 2);

class Tab;

// What the user drags, as the page shows it: rows of premultiplied points without gaps, or none. The pointer holds it at the hotspot.
struct Dragged {
    Vector<uint32_t> points;
    IntSize size;
    IntPoint hotspot;
};

class TabClient {
public:
    virtual ~TabClient() = default;

    virtual void tabChanged(Tab&) = 0; // its name, its address, what can be done with it, or whether it takes what the user does
    virtual void tabNeedsDisplay(Tab&, const IntRect&) = 0; // of the page
    // Null when no page may be opened now.
    virtual Tab* openTabFor(Tab& opener, WKPageConfigurationRef) = 0;
    virtual void openBehind(Tab& opener, WKURLRequestRef) = 0;
    virtual void tabAsksToClose(Tab&) = 0;
    // What the page's network sends is a file and no page.
    virtual void fileComes(Tab&, WKDownloadRef) = 0;
    virtual void pageEnded(Tab&, bool makeRoom) = 0;
    virtual Vector<uint64_t> silenceFiles(uint64_t tab, uint64_t number) = 0;
    virtual bool awaitsFile(uint64_t tab) const = 0;
    // What the page's <select> at a place of the page offers, in the page's words. To be answered by WKPageAnswerList.
    virtual void pageOffers(Tab&, Vector<MenuItem>&&, int chosen, const IntRect&) = 0;
    virtual void pageTakesBack(Tab&) = 0;
    // The page has got a click with the right button, or says so.
    // link: null where there is none.
    virtual void menuWasAsked(Tab&, const String& link, bool isEditable) = 0;
    // The page's answer to lookFor: at how many places the words stand, and which of them is the selected one. Both are the page's word.
    virtual void wordsWereFound(Tab&, const String& words, unsigned count, int index) = 0;
    // To be answered by WKPageTakeDrag.
    virtual void dragBegins(Tab&, Dragged&&) = 0;
    // Whether the page would take it where the pointer is.
    virtual void dragLooks(Tab&, bool isTaken) = 0;
    // What a notice is about may pass without the user, and the notice goes with it.
    // A file notice stays for the user to read even if the page closes itself.
    enum class Until : uint8_t { UserActs, UserActsEvenAfterClose, PageIsHere, PageAnswers };
    virtual void tell(Tab&, const String&, Until = Until::UserActs) = 0;
};

class Tab {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Tab);
    WTF_MAKE_NONCOPYABLE(Tab);
public:
    // Never 0, and never given a second time.
    using Number = uint64_t;
    // A page that another page opened is there from the start; the user's own is empty until something is loaded.
    Tab(TabClient&, Number, WKPageConfigurationRef, const Tab* opener);
    ~Tab();

    Number number() const { return m_number; }
    // The tab whose page opened this one, 0 for the user's own.
    Number opener() const { return m_opener; }
    // The tab whose link the user opened behind it here: no page knows the other.
    Number linkedFrom() const { return m_linkedFrom; }
    // Rises with each page that comes. What the user holds down belongs to one page and not to the tab.
    unsigned pagesSoFar() const { return m_pagesSoFar; }
    WKPageRef page() const;

    void load(const WTF::URL&);
    void loadBehind(Number from, WKURLRequestRef);
    void reload();
    // Ends a load, and gives the page back that is there.
    void stop();
    void goBack();
    void goForward();
    // Has this empty tab load what the user asked the other one for.
    void takeRequestFrom(const Tab&);
    void zoom(int steps); // 0 is back to the page's own size

    // What the page calls itself, or where it is from.
    const String& name() const;
    // Where the page came from, never where it only wants to go: until another page is there this one is what the user sees. What the user asked for
    // themselves is shown at once, and isAsked() says that nothing seen is from there.
    const ShownAddress& shownAddress() const;
    bool isAsked() const { return isWanted() && !isReloading(); }
    unsigned timesLost() const { return m_timesLost; }
    // All of the address, as the user may change it: without a name or a password in it.
    String addressToEdit() const;

    // What the user asked for is on its way.
    bool isAwaited() const { return !!m_navigation; }
    bool keepsLoad() const { return m_navigation || m_wanted.request || m_wanted.item; }
    // It is awaited and may still come. With a trouble it did not.
    bool isOnItsWay() const { return isAsked() && m_trouble.heading.isNull(); }
    bool isLoading() const;
    bool hasPage() const { return m_hasPage; }
    bool canReload() const { return m_hasPage || isAsked(); }
    bool canStop() const { return isLoading() || (isAsked() && m_hasPage); }
    bool canGoBack() const;
    bool canGoForward() const;

    // The page is what stands below the address line, and not something in its place.
    bool isSeen() const { return m_hasPage && !m_isAsleep && !m_isCovered && m_trouble.heading.isNull(); }
    // Another page has come, and what is seen is still the picture of the one before it, or nothing.
    bool awaitsPicture() const { return m_awaitsPicture; }
    // Keys go to a page that is there and that the address line names. Never to one that the user has just left for another.
    bool takesInput() const { return m_hasPage && !m_isAsleep && !isAsked() && m_trouble.heading.isNull() && !m_sheet; }
    // A click goes to what the user sees at that place.
    bool takesClicks() const { return takesInput() && isSeen() && !m_awaitsPicture; }
    // The page is there, and its process has been silent for some seconds.
    bool doesNotAnswer() const;

    // Put aside while the user is at other pages: its process has gone. The tab keeps its name and its address, and loads the page again when it is shown.
    bool isAsleep() const { return m_isAsleep; }
    // Only what the engine can bring back as it was: the page by its address, its place, and the words in its forms.
    bool maySleep() const;
    void fallAsleep();
    void wake();
    int processIdentifier() const;
    MonotonicTime lastSeen() const { return m_lastSeen; }
    bool wasRecentlyVisible(MonotonicTime) const;
    bool pageHasEnded() const { return m_isAsleep || !m_end.isNull(); }
    String pageSite() const { return siteOf(m_lastAddress); }
    // The user has typed into the page that is there.
    // The next place where the words stand is selected and shown. With empty words the marks go that the page has for the last ones.
    void lookFor(const String& words, bool isBackwards, unsigned most);
    // A question that comes of what the page does. Whoever asks once more may be asked to be quiet.
    void askAboutPage(Question&&, bool ofPage = true);
    void askAboutDownload(Question&&, bool samePage);
    void takeFileQuestionsFrom(Tab&);
    void earlierFilesEnded() { m_earlierQuestions = 0; }
    void keepFileNotice(const String&);
    void tellOfFile(const String&);
    String takeFileNotice() { return std::exchange(m_fileNotice, { }); }
    bool isWrittenIn() const { return m_writtenPage && m_writtenPage == m_pagesSoFar; }
    void wasWrittenIn() { m_writtenPage = m_pagesSoFar; }
    // Its user has navigated in this tab or given input to its page, even before the first load finished.
    // The link that opened it behind another tab was pressed in that other tab.
    bool wasUsed() const { return m_wasUsed; }
    // Whose something is, in the middle of a sentence. An address of a frame or a Blob, or its origin, is what the page's process says.
    struct Name {
        String name;
        bool isInside { false };
        String begins() const; // the same at the beginning of one, before a verb
    };
    Name nameOf(const String& address, bool isPage) const;

    // What the page wants an answer to. Until the user has given it, the page gets nothing else from them.
    Sheet* sheet() const { return m_sheet.get(); }
    // The user has answered.
    void answered();
    // The user is done with this tab. False while its page may still ask them to stay: then it closes itself.
    bool mayClose();
    bool isClosing() const { return m_isClosing; }

    // A page may open one other for each time that its user presses something.
    void giveLeaveToOpen() { m_mayOpen = m_wasUsed = true; }
    bool takeLeaveToOpen() { return std::exchange(m_mayOpen, false); }

    // Shown in the page's place.
    struct Trouble {
        String heading;
        String words;
    };
    const Trouble& trouble() const { return m_trouble; }

    void setSize(IntSize);
    void setState(bool isVisible, bool isActive, bool hasKeys);
    // rect is the page's; the page begins `top` rows below the picture's first and is as wide as the picture.
    void paint(const Picture&, int top, const IntRect&);
    // Somebody has painted over the picture of the page before, and nobody can paint that one again.
    void pictureWasDamaged();

private:
    static Tab& from(const void*);
    void changed();
    // What the user asked for. The page that is there may put an end to it, by going on by itself: then it is begun again, and at last without that page.
    struct Wanted {
        enum class Kind : uint8_t { Address, Reload, Item };
        Kind kind { Kind::Address };
        WTF::URL url;
        WKRetainPtr<WKURLRequestRef> request { };
        WKRetainPtr<WKBackForwardListItemRef> item { };
    };
    bool isWanted() const { return !m_wanted.url.isEmpty(); }
    // The page that is there, once more: until it comes this one goes on, and what the user does there counts for more.
    bool isReloading() const { return isWanted() && m_wanted.kind == Wanted::Kind::Reload && m_end.isNull() && m_trouble.heading.isNull(); }
    void load(WKURLRequestRef);
    void want(Wanted&&);
    void begin();
    WKNavigationRef ask();
    void goTo(bool isForward);
    WKBackForwardListItemRef awaitedItem() const;
    WKRetainPtr<WKBackForwardListItemRef> itemToGoTo(bool isForward) const;
    String withWayBack(const String& words) const;
    bool isOwn(WKNavigationRef) const;
    void wasLost();
    void beginAgain();
    bool isSilent() const;
    void endProcess(const String& words);
    void processIsSilent();
    void ask(Question&&);
    void askForPage(WKFrameRef, WKSecurityOriginRef, WKStringRef words, Question&&);
    void askForLogin(WKAuthenticationChallengeRef);
    enum class End : uint8_t { Process, NewPage, TabClosed };
    void dropQuestions(End);
    void refuseWaiting(const Function<bool(const Question&)>& isMeant);
    // What a page wants of the user's files, and what they have chosen so far.
    struct Wish {
        String who;
        bool takesMore { false };
        unsigned page { 0 };
        WKRetainPtr<WKOpenPanelResultListenerRef> listener;
        Vector<String> paths { };
        String names { };
    };
    void askForFile(Wish&&, const String& text, const String& warning);
    void giveFiles(const Wish&);
    void setMaker(WKRetainPtr<WKStringRef>&& origin, bool mayHaveMaker);
    void leaveRequest();
    void processEnded(const String& words);
    void pageCame(WKNavigationRef);
    void failed(WKNavigationRef, WKErrorRef);
    void setTrouble(Trouble&&);
    Trouble troubleOfEnd() const;
    void setCovered(bool);
    void needsDisplay();
    void describe() const;

    TabClient& m_client;
    const Number m_number;
    const Number m_opener;
    Number m_linkedFrom { 0 };
    WKRetainPtr<WKViewRef> m_view;

    std::unique_ptr<Chooser> m_chooser;
    static constexpr size_t mostQuestions = 4, mostDownloadQuestions = 8;
    std::unique_ptr<Sheet> m_sheet;
    Deque<Question> m_questions; // those after it
    unsigned m_questionsOfPage { 0 };
    bool m_isPageSilenced { false };
    unsigned m_earlierQuestions { 0 };
    String m_fileNotice;
    bool m_isClosing { false }; // its user has said so

    // What the user asked for: until its page is there, or, with a trouble, until something else is done.
    Wanted m_wanted;
    WKRetainPtr<WKNavigationRef> m_navigation;
    unsigned m_timesLost { 0 };
    RunLoop::Timer m_againTimer;
    RunLoop::Timer m_askTimer;

    Trouble m_trouble;
    String m_end; // of the page's process: what the user is told of it
    String m_lastAddress; // for a page whose process has ended
    String m_maker; // whose content a page without an address of its own has
    IntSize m_size;
    int m_zoom { 0 };
    unsigned m_pagesSoFar { 0 };
    unsigned m_writtenPage { 0 };
    MonotonicTime m_lastSeen { MonotonicTime::now() };
    MonotonicTime m_cameAt; // the page that is there
    String m_nameAsleep;
    bool m_isAsleep { false };
    bool m_isEndingProcess { false };
    bool m_hasPage;
    bool m_mayOpen { false };
    bool m_wasUsed { false };
    unsigned m_pageWithFiles { 0 };

    RunLoop::Timer m_silenceTimer;

    // After a page has come, the picture is still the one before it. It may stay for a moment, and then nothing is shown until the new one is there.
    bool m_awaitsPicture { false };
    bool m_isCovered { false };
    RunLoop::Timer m_coverTimer;

    bool m_hasBeenVisible { false };
    bool m_isVisible { false }, m_isActive { false }, m_hasKeys { false }, m_hasState { false };

    // Made once for each change and not with every picture.
    mutable bool m_isDescribed { false };
    mutable ShownAddress m_shownAddress;
    mutable String m_name;
};

} // namespace Boosty
