#include "config.h"
#include "Tab.h"

#include <WebKit/WKErrorRef.h>
#include <WebKit/WKFramePolicyListener.h>
#include <WebKit/WKNavigationActionRef.h>
#include <WebKit/WKNavigationResponseRef.h>
#include <WebKit/WKPage.h>
#include <WebKit/WKPageNavigationClient.h>
#include <WebKit/WKPagePrivatePlayStation.h>
#include <WebKit/WKPagePrivateThylacine.h>
#include <WebKit/WKPageStateClient.h>
#include <WebKit/WKPageUIClient.h>
#include <WebKit/WKString.h>
#include <WebKit/WKURL.h>
#include <WebKit/WKURLRequest.h>
#include <WebKit/WKView.h>
#include <cmath>
#include <limits>
#include <wtf/Vector.h>
#include <wtf/text/CString.h>
#include <wtf/text/MakeString.h>

namespace Boosty {

static constexpr size_t longestTitle = 1000;

// curl's numbers, which it does not change.
enum CurlError { NoSuchName = 6, NoConnection = 7, PartialFile = 18, TimedOut = 28, NoSecureConnection = 35, TooManyRedirects = 47, GotNothing = 52, SendError = 55, ReceiveError = 56, NotProven = 60 };

static String toString(WKStringRef string, size_t longest = std::numeric_limits<unsigned>::max() / 2)
{
    if (!string)
        return emptyString();
    static_assert(sizeof(WKChar) == sizeof(char16_t));
    Vector<WKChar> buffer(std::min(WKStringGetLength(string), longest));
    auto length = WKStringGetCharacters(string, buffer.mutableSpan().data(), buffer.size());
    return String { spanReinterpretCast<const char16_t>(buffer.span().first(length)) };
}

static String toString(WKRetainPtr<WKURLRef>&& url, size_t longest = std::numeric_limits<unsigned>::max() / 2)
{
    return url ? toString(adoptWK(WKURLCopyString(url.get())).get(), longest) : emptyString();
}

static WKRetainPtr<WKURLRef> toWK(const URL& url)
{
    return adoptWK(WKURLCreateWithUTF8CString(url.string().utf8().data()));
}

// Why a page did not come, in the browser's words: the error's own come from the page's process. Null when somebody wanted it to end.
static String wordsOf(WKErrorRef error)
{
    auto domain = toString(adoptWK(WKErrorCopyDomain(error)).get(), 100);
    int code = WKErrorGetErrorCode(error);
    if (domain == "CurlErrorDomain"_s) {
        switch (code) {
        case NoSuchName:
            return "No computer with this name was found."_s;
        case NoConnection:
            return "Nothing answers at this address."_s;
        case TimedOut:
            return "The server took too long to answer."_s;
        case NoSecureConnection:
            return "The server and Boosty did not agree on a secure connection."_s;
        case NotProven:
            return "The server did not prove that it is the one in the address: its certificate is not one to trust."_s;
        case TooManyRedirects:
            return "The server sends its visitors round in a circle."_s;
        case GotNothing:
        case SendError:
        case ReceiveError:
        case PartialFile:
            return "The connection to the server broke off."_s;
        }
        return makeString("The page could not be fetched (curl's error "_s, code, ")."_s);
    }
    if (domain == "ThylacineErrorDomain"_s && code == kWKErrorCodeThylacineProcessEnded)
        return "The process that was to show it came to an end."_s;
    switch (code) {
    case kWKErrorCodeCancelled:
    case kWKErrorCodeFrameLoadInterruptedByPolicyChange:
        return { };
    case kWKErrorCodeFileDoesNotExist:
        return "There is no such file, or it may not be read."_s;
    case kWKErrorCodeCannotUseRestrictedPort:
        return "Boosty does not ask for pages at this port: another service has it."_s;
    }
    return makeString("The engine did not load it (its error "_s, code, ")."_s);
}

Tab& Tab::from(const void* info)
{
    return *static_cast<Tab*>(const_cast<void*>(info));
}

Tab::Tab(TabClient& client, Number number, WKPageConfigurationRef configuration, const Tab* opener)
    : m_client(client)
    , m_number(number)
    , m_view(adoptWK(WKViewCreate(configuration)))
    , m_maker(opener ? opener->m_maker : String { })
    , m_hasPage(opener)
    , m_coverTimer(RunLoop::mainSingleton(), "Boosty: the picture of the page before"_s, [this] {
        if (m_awaitsPicture)
            setCovered(true);
    })
{
    WKViewClientV0 viewClient { };
    viewClient.base.clientInfo = this;
    viewClient.setViewNeedsDisplay = [](WKViewRef, WKRect rect, const void* info) {
        auto& tab = from(info);
        if (std::exchange(tab.m_awaitsPicture, false)) {
            tab.m_coverTimer.stop();
            tab.m_isCovered = false;
            return tab.needsDisplay();
        }
        IntPoint from { static_cast<int>(std::floor(rect.origin.x)), static_cast<int>(std::floor(rect.origin.y)) };
        IntPoint to { static_cast<int>(std::ceil(rect.origin.x + rect.size.width)), static_cast<int>(std::ceil(rect.origin.y + rect.size.height)) };
        tab.m_client.tabNeedsDisplay(tab, { from, to - from });
    };
    WKViewSetViewClient(m_view.get(), &viewClient.base);

    WKPageNavigationClientV1 navigationClient { };
    navigationClient.base.version = 1;
    navigationClient.base.clientInfo = this;
    navigationClient.decidePolicyForNavigationAction = [](WKPageRef, WKNavigationActionRef action, WKFramePolicyListenerRef listener, WKTypeRef, const void* info) {
        auto& tab = from(info);
        auto type = WKNavigationActionGetNavigationType(action);
        if (type == kWKFrameNavigationTypeFormResubmitted) {
            WKFramePolicyListenerIgnore(listener);
            return tab.m_client.tell(tab, "This page was the answer to a form. To see it again, send the form again."_s);
        }
        if (type == kWKFrameNavigationTypeLinkClicked && WKNavigationActionIsForPageOfItsOwn(action)) {
            WKFramePolicyListenerIgnore(listener);
            auto request = adoptWK(WKNavigationActionCopyRequest(action));
            // The engine shows other addresses to the page that made them, or not at all.
            if (URL url { toString(adoptWK(WKURLRequestCopyURL(request.get()))) }; !url.protocolIsInHTTPFamily() && !url.protocolIsFile())
                return tab.m_client.tell(tab, "A link of this kind opens in its own page only."_s);
            return tab.m_client.openBehind(tab, request.get());
        }
        WKFramePolicyListenerUse(listener);
    };
    navigationClient.decidePolicyForNavigationResponse = [](WKPageRef, WKNavigationResponseRef response, WKFramePolicyListenerRef listener, WKTypeRef, const void* info) {
        if (WKNavigationResponseCanShowMIMEType(response))
            return WKFramePolicyListenerUse(listener);
        WKFramePolicyListenerIgnore(listener);
        auto& tab = from(info);
        tab.m_client.tell(tab, "Boosty cannot show a file of this kind, and it cannot save files yet."_s);
    };
    navigationClient.didStartProvisionalNavigation = [](WKPageRef, WKNavigationRef, WKTypeRef, const void* info) {
        auto& tab = from(info);
        tab.m_isLoading = true;
        tab.changed();
    };
    navigationClient.didCommitNavigation = [](WKPageRef, WKNavigationRef navigation, WKTypeRef, const void* info) {
        from(info).pageCame(navigation);
    };
    navigationClient.didSameDocumentNavigation = [](WKPageRef, WKNavigationRef, WKSameDocumentNavigationType, WKTypeRef, const void* info) {
        auto& tab = from(info);
        // The user may ask for another place in the page that is there. No load comes of that, and the engine tells of it as the page's own doing.
        if (tab.isAwaited() && URL { toString(adoptWK(WKPageCopyCommittedURL(tab.page()))) } == tab.m_requested)
            tab.leaveRequest();
        tab.changed();
    };
    navigationClient.didFinishNavigation = [](WKPageRef, WKNavigationRef, WKTypeRef, const void* info) {
        auto& tab = from(info);
        tab.m_isLoading = false;
        tab.changed();
    };
    navigationClient.didFailProvisionalNavigation = [](WKPageRef, WKNavigationRef navigation, WKErrorRef error, WKTypeRef, const void* info) {
        from(info).failed(navigation, error);
    };
    navigationClient.didFailNavigation = [](WKPageRef, WKNavigationRef, WKErrorRef, WKTypeRef, const void* info) {
        // A part of the page is there, and stays.
        auto& tab = from(info);
        tab.m_isLoading = false;
        tab.changed();
    };
    navigationClient.webProcessDidTerminate = [](WKPageRef, WKProcessTerminationReason reason, const void* info) {
        // A process that is not needed any more: another one has the page.
        if (reason == kWKProcessTerminationReasonRequestedByClient)
            return;
        from(info).processEnded(reason == kWKProcessTerminationReasonExceededMemoryLimit ? "It needed more memory than a page may have. Ctrl+R loads it again."_s
            : "Its process came to an end. The other pages are not touched by that. Ctrl+R loads it again."_s);
    };
    WKPageSetPageNavigationClient(page(), &navigationClient.base);

    WKPageStateClientV0 stateClient { };
    stateClient.base.clientInfo = this;
    stateClient.didChangeTitle = stateClient.didChangeActiveURL = stateClient.didChangeCanGoBack = stateClient.didChangeCanGoForward = [](const void* info) {
        from(info).changed();
    };
    WKPageSetPageStateClient(page(), &stateClient.base);

    WKPageUIClientV6 uiClient { };
    uiClient.base.version = 6;
    uiClient.base.clientInfo = this;
    uiClient.createNewPage = [](WKPageRef, WKPageConfigurationRef configuration, WKNavigationActionRef, WKWindowFeaturesRef, const void* info) -> WKPageRef {
        auto& tab = from(info);
        auto* opened = tab.m_client.openTabFor(tab, configuration);
        if (!opened)
            return nullptr;
        WKRetain(opened->page());
        return opened->page();
    };
    uiClient.close = [](WKPageRef, const void* info) {
        auto& tab = from(info);
        tab.m_client.tabAsksToClose(tab);
    };
    WKPageSetPageUIClient(page(), &uiClient.base);
}

Tab::~Tab()
{
    WKPageSetPageUIClient(page(), nullptr);
    WKPageSetPageStateClient(page(), nullptr);
    WKPageSetPageNavigationClient(page(), nullptr);
    WKViewSetViewClient(m_view.get(), nullptr);
    WKPageClose(page());
}

WKPageRef Tab::page() const
{
    return WKViewGetPage(m_view.get());
}

void Tab::changed()
{
    m_isDescribed = false;
    m_client.tabChanged(*this);
}

// Loading.

template<typename Function> void Tab::begin(const URL& url, Function&& function)
{
    // The one before may end while this one begins, and it is not asked for any more.
    m_navigation = nullptr;
    auto navigation = adoptWK(function());
    m_navigation = navigation;
    m_requested = url;
    // A trouble goes at once, and the page from before it does not come back for as long as the new one takes.
    if (!m_trouble.heading.isNull()) {
        setCovered(true);
        setTrouble({ });
    }
    if (!m_navigation)
        setTrouble({ "This page did not load"_s, "The engine did not take this address."_s });
    changed();
}

void Tab::load(const URL& url)
{
    // A local page may read what lies beside and below it.
    if (url.protocolIsFile()) {
        m_request = nullptr;
        return begin(url, [&] { return WKPageBeginLoadOfFile(page(), toWK(url).get(), toWK(url.truncatedForUseAsBase()).get()); });
    }
    load(adoptWK(WKURLRequestCreateWithWKURL(toWK(url).get())).get());
}

// The request says more than its address: which site it came from decides what goes along with it.
void Tab::load(WKURLRequestRef request)
{
    URL url { toString(adoptWK(WKURLRequestCopyURL(request))) };
    if (url.protocolIsFile())
        return load(url);
    m_request = request;
    begin(url, [&] { return WKPageBeginLoad(page(), m_request.get()); });
}

void Tab::reload()
{
    // A page that never came has nothing that could be loaded again.
    if (isAsked()) {
        if (m_request)
            return load(WKRetainPtr { m_request }.get());
        return load(URL { m_requested });
    }
    if (m_hasPage)
        WKPageReload(page());
}

bool Tab::isOwn(WKNavigationRef navigation) const
{
    return navigation && navigation == m_navigation.get();
}

// The user does not want it any more, or it cannot come: the page that is there is the one that counts.
void Tab::leaveRequest()
{
    if (!isAsked())
        return;
    m_requested = { };
    m_navigation = nullptr;
    if (m_hasPage && !m_awaitsPicture)
        setCovered(false);
    setTrouble(m_end.isNull() ? Trouble { } : Trouble { "This page has ended"_s, m_end });
}

void Tab::processEnded(const String& words)
{
    m_isLoading = false;
    m_end = words;
    if (isAwaited()) {
        m_navigation = nullptr;
        setTrouble({ "This page did not load"_s, "The process that was to show it came to an end."_s });
    } else if (!isAsked())
        setTrouble({ "This page has ended"_s, words });
    changed();
}

void Tab::stop()
{
    WKPageStopLoading(page());
    m_isLoading = false;
    leaveRequest();
    changed();
}

void Tab::goBack()
{
    // Behind what did not load lies the page that is there.
    if (isAsked() && !isAwaited() && m_hasPage) {
        leaveRequest();
        return changed();
    }
    if (!WKPageCanGoBack(page()))
        return;
    leaveRequest();
    WKPageGoBack(page());
    changed();
}

void Tab::goForward()
{
    if (!WKPageCanGoForward(page()))
        return;
    leaveRequest();
    WKPageGoForward(page());
    changed();
}

bool Tab::canGoBack() const
{
    return (isAsked() && !isAwaited() && m_hasPage) || WKPageCanGoBack(page());
}

bool Tab::canGoForward() const
{
    return WKPageCanGoForward(page());
}

void Tab::pageCame(WKNavigationRef navigation)
{
    bool isAnswer = isOwn(navigation);
    // Another one may come while the user's is on its way: that one was faster, and the user's is still awaited.
    if (isAnswer || !isAwaited()) {
        m_requested = { };
        m_navigation = nullptr;
    }

    m_lastAddress = toString(adoptWK(WKPageCopyCommittedURL(page())), longestShown + 1);
    // A page without an address of its own has its content from the one before it, or from nobody when the user asked for it.
    if (auto address = Boosty::shownAddress(m_lastAddress); !m_lastAddress.isEmpty() && !URL { m_lastAddress }.isAboutBlank())
        m_maker = address.site;
    else if (isAnswer)
        m_maker = { };

    static constexpr Seconds longest = 300_ms;
    if (!std::exchange(m_hasPage, true) || m_isCovered || !m_trouble.heading.isNull())
        setCovered(true);
    else
        m_coverTimer.startOneShot(longest);
    m_awaitsPicture = true;
    m_end = { };
    setTrouble({ });
    changed();
}

void Tab::failed(WKNavigationRef navigation, WKErrorRef error)
{
    auto words = wordsOf(error);
    m_isLoading = false;
    if (isOwn(navigation)) {
        m_navigation = nullptr;
        if (words.isNull()) {
            leaveRequest();
            // The user's own Escape has left the request before this is heard.
            if (WKErrorGetErrorCode(error) == kWKErrorCodeCancelled)
                m_client.tell(*this, "The page that is here went on by itself, and that ended what you had asked for. Ask for it again."_s);
        } else
            setTrouble({ "This page did not load"_s, WTF::move(words) });
    } else if (!words.isNull() && !isAsked())
        m_client.tell(*this, words);
    changed();
}

void Tab::setTrouble(Trouble&& trouble)
{
    if (m_trouble.heading.isNull() && trouble.heading.isNull())
        return;
    m_trouble = WTF::move(trouble);
    needsDisplay();
}

void Tab::setCovered(bool isCovered)
{
    if (std::exchange(m_isCovered, isCovered) != isCovered)
        needsDisplay();
}

void Tab::needsDisplay()
{
    m_client.tabNeedsDisplay(*this, { { }, m_size });
}

void Tab::zoom(int steps)
{
    m_zoom = steps ? std::clamp(m_zoom + steps, -6, 12) : 0;
    WKPageSetPageZoomFactor(page(), std::pow(1.1, m_zoom));
}

// What the window says of it.

void Tab::describe() const
{
    if (std::exchange(m_isDescribed, true))
        return;

    if (isAsked()) {
        m_shownAddress = Boosty::shownAddress(m_requested.string());
        // The sign says how the page came that is there, and this one is not.
        m_shownAddress.mark = ShownAddress::Mark::None;
    } else if (!m_hasPage)
        m_shownAddress = { };
    else {
        auto address = toString(adoptWK(WKPageCopyCommittedURL(page())), longestShown + 1);
        if (address.isEmpty() && !m_end.isNull())
            address = m_lastAddress;
        if (address.isEmpty() || URL { address }.isAboutBlank())
            m_shownAddress = { { }, "about:blank"_s, m_maker.isEmpty() ? String { } : makeString("  made by "_s, m_maker), ShownAddress::Mark::None };
        else
            m_shownAddress = Boosty::shownAddress(address);
        if (!m_end.isNull())
            m_shownAddress.mark = ShownAddress::Mark::None;
    }

    m_name = isAsked() ? String { } : oneLine(toString(adoptWK(WKPageCopyTitle(page())).get(), longestTitle));
    if (m_name.isEmpty())
        m_name = m_shownAddress.site;
    if (m_name.isEmpty())
        m_name = "New page"_s;
}

const String& Tab::name() const
{
    describe();
    return m_name;
}

const ShownAddress& Tab::shownAddress() const
{
    describe();
    return m_shownAddress;
}

String Tab::addressToEdit() const
{
    URL url = m_requested;
    if (!isAsked() && m_hasPage) {
        auto address = toString(adoptWK(WKPageCopyCommittedURL(page())));
        url = URL { address.isEmpty() && !m_end.isNull() ? m_lastAddress : address };
    }
    url.removeCredentials();
    return url.string();
}

void Tab::setSize(IntSize size)
{
    if (std::exchange(m_size, size) != size)
        WKViewSetSize(m_view.get(), WKSizeMake(size.width(), size.height()));
}

void Tab::setState(bool isVisible, bool isActive, bool hasKeys)
{
    isActive &= isVisible;
    hasKeys &= isActive;
    // The engine takes a new view for one that is seen and has the keys.
    bool isFirst = !std::exchange(m_hasState, true);
    if (std::exchange(m_isVisible, isVisible) != isVisible || isFirst)
        WKViewSetVisible(m_view.get(), isVisible);
    if (std::exchange(m_isActive, isActive) != isActive || isFirst)
        WKViewSetActive(m_view.get(), isActive);
    if (std::exchange(m_hasKeys, hasKeys) != hasKeys || isFirst)
        WKViewSetFocus(m_view.get(), hasKeys);
}

void Tab::paint(const Picture& picture, int top, const IntRect& rect)
{
    auto* first = picture.pixels + static_cast<size_t>(top) * picture.size.width();
    WKPagePaint(page(), reinterpret_cast<unsigned char*>(first), WKSizeMake(picture.size.width(), picture.size.height() - top),
        WKRectMake(rect.x(), rect.y(), rect.width(), rect.height()));
}

} // namespace Boosty
