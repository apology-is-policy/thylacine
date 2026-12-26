// One page and what the window has to know of it. The page runs in a process of its own; everything here is the browser's side.
#pragma once

#include "Screen.h"
#include <WebKit/WKBase.h>
#include <WebKit/WKRetainPtr.h>
#include <wtf/URL.h>

namespace Boosty {

class Tab;

class TabClient {
public:
    virtual ~TabClient() = default;

    virtual void tabChanged(Tab&) = 0; // its title, its address, or what can be done with it
    virtual void tabNeedsDisplay(Tab&, const IntRect&) = 0; // of the page
    // Null when there is no room for one more.
    virtual Tab* openTabFor(Tab& opener, WKPageConfigurationRef) = 0;
    virtual void openBehind(Tab& opener, const WTF::URL&) = 0;
    virtual void tabAsksToClose(Tab&) = 0;
    virtual void tell(Tab&, const String&) = 0;
};

class Tab {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Tab);
    WTF_MAKE_NONCOPYABLE(Tab);
public:
    // A page that another page opened is there from the start; the user's own is empty until something is loaded.
    enum class Kind : bool { Empty, Opened };
    Tab(TabClient&, WKPageConfigurationRef, Kind);
    ~Tab();

    WKPageRef page() const;

    void load(const WTF::URL&);
    void reload();
    void stop();
    void goBack();
    void goForward();
    void zoom(int steps); // 0 is back to the page's own size

    String title() const;
    // Where the page came from, never where it only wants to go: until another page is there this one is what the user sees. What the user asked for
    // themselves is shown at once.
    WTF::URL address() const;
    // Its address is only asked for: what is seen is the page before it, or nothing.
    bool isAwaited() const { return !m_requested.isEmpty(); }
    bool isLoading() const { return m_isLoading; }
    bool hasPage() const { return m_hasPage; }
    bool canReload() const { return m_hasPage || isAwaited(); }
    bool canGoBack() const;
    bool canGoForward() const;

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
    void changed() { m_client.tabChanged(*this); }
    void failed(WKErrorRef);
    void setTrouble(Trouble&&);

    TabClient& m_client;
    WKRetainPtr<WKViewRef> m_view;
    WTF::URL m_requested;
    Trouble m_trouble;
    IntSize m_size;
    int m_zoom { 0 };
    bool m_isLoading { false };
    bool m_hasPage;
};

} // namespace Boosty
