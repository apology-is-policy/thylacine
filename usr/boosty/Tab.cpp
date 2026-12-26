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
#include <wtf/Vector.h>
#include <wtf/text/CString.h>
#include <wtf/text/MakeString.h>

namespace Boosty {

static String toString(WKStringRef string)
{
    if (!string)
        return emptyString();
    Vector<char> buffer(WKStringGetMaximumUTF8CStringSize(string));
    auto length = WKStringGetUTF8CString(string, buffer.mutableSpan().data(), buffer.size());
    return length ? String::fromUTF8(buffer.span().first(length - 1)) : emptyString();
}

static URL toURL(WKRetainPtr<WKURLRef>&& url)
{
    return url ? URL { toString(adoptWK(WKURLCopyString(url.get())).get()) } : URL { };
}

static WKRetainPtr<WKURLRef> toWK(const URL& url)
{
    return adoptWK(WKURLCreateWithUTF8CString(url.string().utf8().data()));
}

Tab& Tab::from(const void* info)
{
    return *static_cast<Tab*>(const_cast<void*>(info));
}

Tab::Tab(TabClient& client, WKPageConfigurationRef configuration, Kind kind)
    : m_client(client)
    , m_view(adoptWK(WKViewCreate(configuration)))
    , m_hasPage(kind == Kind::Opened)
{
    WKViewClientV0 viewClient { };
    viewClient.base.clientInfo = this;
    viewClient.setViewNeedsDisplay = [](WKViewRef, WKRect rect, const void* info) {
        auto& tab = from(info);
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
            return tab.m_client.openBehind(tab, toURL(adoptWK(WKURLRequestCopyURL(request.get()))));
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
    navigationClient.didCommitNavigation = [](WKPageRef, WKNavigationRef, WKTypeRef, const void* info) {
        auto& tab = from(info);
        tab.m_requested = { };
        if (!std::exchange(tab.m_hasPage, true))
            tab.m_client.tabNeedsDisplay(tab, { { }, tab.m_size });
        tab.setTrouble({ });
        tab.changed();
    };
    navigationClient.didFinishNavigation = [](WKPageRef, WKNavigationRef, WKTypeRef, const void* info) {
        auto& tab = from(info);
        tab.m_isLoading = false;
        tab.changed();
    };
    navigationClient.didFailProvisionalNavigation = [](WKPageRef, WKNavigationRef, WKErrorRef error, WKTypeRef, const void* info) {
        from(info).failed(error);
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
        auto& tab = from(info);
        tab.m_isLoading = false;
        tab.setTrouble({ "This page has ended"_s, reason == kWKProcessTerminationReasonExceededMemoryLimit ? "It needed more memory than a page may have. Ctrl+R loads it again."_s
            : "Its process came to an end. The other pages are not touched by that. Ctrl+R loads it again."_s });
        tab.changed();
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

void Tab::load(const URL& url)
{
    m_requested = url;
    m_isLoading = true;
    // A local page may read what lies beside and below it.
    if (url.protocolIsFile())
        WKPageLoadFile(page(), toWK(url).get(), toWK(url.truncatedForUseAsBase()).get());
    else
        WKPageLoadURL(page(), toWK(url).get());
    changed();
}

void Tab::reload()
{
    // A page that never came has nothing that could be loaded again.
    if (auto url = m_requested; !url.isEmpty())
        return load(url);
    if (m_hasPage)
        WKPageReload(page());
}

void Tab::stop()
{
    WKPageStopLoading(page());
}

void Tab::goBack()
{
    m_requested = { };
    WKPageGoBack(page());
}

void Tab::goForward()
{
    m_requested = { };
    WKPageGoForward(page());
}

void Tab::zoom(int steps)
{
    m_zoom = steps ? std::clamp(m_zoom + steps, -6, 12) : 0;
    WKPageSetPageZoomFactor(page(), std::pow(1.1, m_zoom));
}

String Tab::title() const
{
    if (!m_requested.isEmpty() && m_trouble.heading.isNull())
        return { };
    return toString(adoptWK(WKPageCopyTitle(page())).get());
}

URL Tab::address() const
{
    return m_requested.isEmpty() ? toURL(adoptWK(WKPageCopyCommittedURL(page()))) : m_requested;
}

bool Tab::canGoBack() const
{
    return WKPageCanGoBack(page());
}

bool Tab::canGoForward() const
{
    return WKPageCanGoForward(page());
}

void Tab::failed(WKErrorRef error)
{
    m_isLoading = false;
    auto code = WKErrorGetErrorCode(error);
    if (code != kWKErrorCodeCancelled && code != kWKErrorCodeFrameLoadInterruptedByPolicyChange) {
        // The words may hold a name that the page's server gave.
        auto words = toString(adoptWK(WKErrorCopyLocalizedDescription(error)).get());
        if (m_requested.isEmpty())
            m_client.tell(*this, words);
        else
            setTrouble({ "This page did not load"_s, WTF::move(words) });
    } else
        m_requested = { };
    changed();
}

void Tab::setTrouble(Trouble&& trouble)
{
    if (m_trouble.heading.isNull() && trouble.heading.isNull())
        return;
    m_trouble = WTF::move(trouble);
    m_client.tabNeedsDisplay(*this, { { }, m_size });
}

void Tab::setSize(IntSize size)
{
    if (std::exchange(m_size, size) != size)
        WKViewSetSize(m_view.get(), WKSizeMake(size.width(), size.height()));
}

void Tab::setState(bool isVisible, bool isActive, bool hasKeys)
{
    WKViewSetVisible(m_view.get(), isVisible);
    WKViewSetActive(m_view.get(), isVisible && isActive);
    WKViewSetFocus(m_view.get(), isVisible && isActive && hasKeys);
}

void Tab::paint(const Picture& picture, int top, const IntRect& rect)
{
    auto* first = picture.pixels + static_cast<size_t>(top) * picture.size.width();
    WKPagePaint(page(), reinterpret_cast<unsigned char*>(first), WKSizeMake(picture.size.width(), picture.size.height() - top),
        WKRectMake(rect.x(), rect.y(), rect.width(), rect.height()));
}

} // namespace Boosty
