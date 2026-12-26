// One page and what the window has to know of it. The page runs in a process of its own; everything here is the browser's side.
#pragma once

#include "Address.h"
#include "Screen.h"
#include <WebKit/WKBase.h>
#include <WebKit/WKRetainPtr.h>
#include <wtf/RunLoop.h>
#include <wtf/URL.h>

namespace Boosty {

class Tab;

class TabClient {
public:
    virtual ~TabClient() = default;

    virtual void tabChanged(Tab&) = 0; // its name, its address, what can be done with it, or whether it takes what the user does
    virtual void tabNeedsDisplay(Tab&, const IntRect&) = 0; // of the page
    // Null when no page may be opened now.
    virtual Tab* openTabFor(Tab& opener, WKPageConfigurationRef) = 0;
    virtual void openBehind(Tab& opener, WKURLRequestRef) = 0;
    virtual void tabAsksToClose(Tab&) = 0;
    virtual void tell(Tab&, const String&) = 0;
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
    WKPageRef page() const;

    void load(const WTF::URL&);
    void load(WKURLRequestRef);
    void reload();
    // Ends a load, and gives the page back that is there.
    void stop();
    void goBack();
    void goForward();
    void zoom(int steps); // 0 is back to the page's own size

    // What the page calls itself, or where it is from.
    const String& name() const;
    // Where the page came from, never where it only wants to go: until another page is there this one is what the user sees. What the user asked for
    // themselves is shown at once, and isAsked() says that nothing seen is from there.
    const ShownAddress& shownAddress() const;
    bool isAsked() const { return !m_requested.isEmpty(); }
    // All of the address, as the user may change it: without a name or a password in it.
    String addressToEdit() const;

    // What the user asked for is on its way.
    bool isAwaited() const { return !!m_navigation; }
    bool isLoading() const { return isAwaited() || m_isLoading; }
    bool hasPage() const { return m_hasPage; }
    bool canReload() const { return m_hasPage || isAsked(); }
    bool canStop() const { return isLoading() || (isAsked() && m_hasPage); }
    bool canGoBack() const;
    bool canGoForward() const;

    // The page is what stands below the address line, and not something in its place.
    bool isSeen() const { return m_hasPage && !m_isCovered && m_trouble.heading.isNull(); }
    // Keys and buttons go to a page that is there and that the address line names. Never to one that the user has just left for another.
    bool takesInput() const { return m_hasPage && !isAsked() && m_trouble.heading.isNull(); }

    // A page may open one other for each time that its user presses something.
    void giveLeaveToOpen() { m_mayOpen = true; }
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

private:
    static Tab& from(const void*);
    void changed();
    template<typename Function> void begin(const WTF::URL&, Function&&);
    bool isOwn(WKNavigationRef) const;
    void leaveRequest();
    void processEnded(const String& words);
    void pageCame(WKNavigationRef);
    void failed(WKNavigationRef, WKErrorRef);
    void setTrouble(Trouble&&);
    void setCovered(bool);
    void needsDisplay();
    void describe() const;

    TabClient& m_client;
    const Number m_number;
    WKRetainPtr<WKViewRef> m_view;

    // What the user asked for: until its page is there, or, with a trouble, until something else is done.
    WTF::URL m_requested;
    WKRetainPtr<WKURLRequestRef> m_request;
    WKRetainPtr<WKNavigationRef> m_navigation;

    Trouble m_trouble;
    String m_end; // of the page's process: what the user is told of it
    String m_lastAddress; // for a page whose process has ended
    String m_maker; // the site that a page without an address of its own has its content from
    IntSize m_size;
    int m_zoom { 0 };
    bool m_isLoading { false };
    bool m_hasPage;
    bool m_mayOpen { false };

    // After a page has come, the picture is still the one before it. It may stay for a moment, and then nothing is shown until the new one is there.
    bool m_awaitsPicture { false };
    bool m_isCovered { false };
    RunLoop::Timer m_coverTimer;

    bool m_isVisible { false }, m_isActive { false }, m_hasKeys { false }, m_hasState { false };

    // Made once for each change and not with every picture.
    mutable bool m_isDescribed { false };
    mutable ShownAddress m_shownAddress;
    mutable String m_name;
};

} // namespace Boosty
