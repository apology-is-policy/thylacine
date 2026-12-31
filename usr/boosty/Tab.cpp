#include "config.h"
#include "Tab.h"

#include <WebKit/WKBackForwardListRef.h>
#include <WebKit/WKErrorRef.h>
#include <WebKit/WKFramePolicyListener.h>
#include <WebKit/WKNavigationActionRef.h>
#include <WebKit/WKNavigationResponseRef.h>
#include <WebKit/WKPage.h>
#include <WebKit/WKPageNavigationClient.h>
#include <WebKit/WKPagePrivate.h>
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
    if (domain == "ThylacineErrorDomain"_s && code == kWKErrorCodeThylacineEndedItself)
        return "The website ended the load by itself."_s;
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
    , m_opener(opener ? opener->number() : 0)
    , m_view(adoptWK(WKViewCreate(configuration)))
    , m_againTimer(RunLoop::mainSingleton(), "Boosty: once more"_s, [this] { beginAgain(); })
    , m_askTimer(RunLoop::mainSingleton(), "Boosty: whether the page answers"_s, [this] {
        if (!isAwaited())
            return m_askTimer.stop();
        WKPageAskForAnswer(page());
    })
    , m_hasPage(opener)
    , m_silenceTimer(RunLoop::mainSingleton(), "Boosty: a page does not answer"_s, [this] { processIsSilent(); })
    , m_coverTimer(RunLoop::mainSingleton(), "Boosty: the picture of the page before"_s, [this] {
        if (!m_awaitsPicture)
            return;
        setCovered(true);
        // It may have been fetched before the page's coming was heard, and one that stands still paints no other.
        WKPageForceRepaint(page(), nullptr, [](WKErrorRef, void*) { });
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
    navigationClient.decidePolicyForNavigationAction = [](WKPageRef pageRef, WKNavigationActionRef action, WKFramePolicyListenerRef listener, WKTypeRef, const void* info) {
        auto& tab = from(info);
        auto type = WKNavigationActionGetNavigationType(action);
        if (type == kWKFrameNavigationTypeFormResubmitted) {
            WKFramePolicyListenerIgnore(listener);
            // The user's way back ends here, and no page has put an end to it.
            if (WKNavigationActionIsOf(action, tab.m_navigation.get())) {
                tab.leaveRequest();
                tab.changed();
            }
            return tab.m_client.tell(tab, "This page was the answer to a form. To see it again, send the form again."_s);
        }
        if (type == kWKFrameNavigationTypeLinkClicked && WKNavigationActionIsForPageOfItsOwn(action)) {
            auto request = adoptWK(WKNavigationActionCopyRequestForNewTab(action, pageRef));
            WKFramePolicyListenerIgnore(listener);
            if (!request)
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
    navigationClient.didCommitNavigation = [](WKPageRef, WKNavigationRef navigation, WKTypeRef, const void* info) {
        from(info).pageCame(navigation);
    };
    navigationClient.didSameDocumentNavigation = [](WKPageRef, WKNavigationRef navigation, WKSameDocumentNavigationType, WKTypeRef, const void* info) {
        auto& tab = from(info);
        // The user may ask for another place in the page that is there. No load comes of that, and the page may have changed its address since.
        if (tab.isOwn(navigation))
            tab.leaveRequest();
        tab.m_lastAddress = toString(adoptWK(WKPageCopyCommittedURL(tab.page())));
        tab.changed();
    };
    navigationClient.didFailProvisionalNavigation = [](WKPageRef, WKNavigationRef navigation, WKErrorRef error, WKTypeRef, const void* info) {
        from(info).failed(navigation, error);
    };
    navigationClient.webProcessDidTerminate = [](WKPageRef, WKProcessTerminationReason reason, const void* info) {
        auto& tab = from(info);
        // This tab wanted that, and goes on. Another one may have had the same process.
        if (reason == kWKProcessTerminationReasonRequestedByClient && tab.m_isEndingProcess)
            return;
        tab.processEnded(tab.withWayBack(reason == kWKProcessTerminationReasonExceededMemoryLimit ? "It needed more memory than a page may have."_s
            : "Its process came to an end. The other pages are not touched by that."_s));
    };
    WKPageSetPageNavigationClient(page(), &navigationClient.base);

    WKPageStateClientV0 stateClient { };
    stateClient.base.clientInfo = this;
    stateClient.didChangeTitle = stateClient.didChangeActiveURL = stateClient.didChangeCanGoBack = stateClient.didChangeCanGoForward = stateClient.didChangeIsLoading = [](const void* info) {
        from(info).changed();
    };
    stateClient.didChangeWebProcessIsResponsive = [](const void* info) {
        // The engine is going through the pages of that process, and some of them may have to go.
        from(info).m_silenceTimer.startOneShot(0_s);
    };
    WKPageSetPageStateClient(page(), &stateClient.base);

    WKPageUIClientV6 uiClient { };
    uiClient.base.version = 6;
    uiClient.base.clientInfo = this;
    uiClient.createNewPage = [](WKPageRef, WKPageConfigurationRef configuration, WKNavigationActionRef action, WKWindowFeaturesRef, const void* info) -> WKPageRef {
        auto& tab = from(info);
        auto* opened = tab.m_client.openTabFor(tab, configuration);
        if (!opened)
            return nullptr;
        // Until a page comes, and that may be never, whoever opened it writes there.
        opened->setMaker(adoptWK(WKNavigationActionCopyOriginOfSource(action)), true);
        opened->changed();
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

void Tab::want(Wanted&& wanted)
{
    m_timesLost = 0;
    m_wanted = WTF::move(wanted);
    begin();
}

void Tab::begin()
{
    // The one before may end while this one begins, and it is not asked for any more.
    m_navigation = nullptr;
    m_againTimer.stop();
    // A process that does not answer would be asked first, and what is wanted here is another page.
    if (isSilent())
        endProcess("It did not answer any more."_s);
    m_navigation = adoptWK(ask());
    if (!m_navigation && m_wanted.kind == Wanted::Kind::Reload) {
        leaveRequest();
        changed();
        return m_client.tell(*this, "There is nothing here that could be loaded again."_s);
    }
    // A trouble goes at once, and the page from before it does not come back for as long as the new one takes. When it is loaded once more itself, it is
    // still the one that is there, and gets what the user types.
    if (!m_trouble.heading.isNull()) {
        if (m_wanted.kind != Wanted::Kind::Reload || !m_end.isNull())
            setCovered(true);
        else if (!m_awaitsPicture)
            setCovered(false);
        setTrouble({ });
    }
    if (m_navigation)
        m_askTimer.startRepeating(1_s);
    else
        setTrouble({ "This page did not load"_s, "The engine did not take this address."_s });
    changed();
}

WKNavigationRef Tab::ask()
{
    auto& url = m_wanted.url;
    switch (m_wanted.kind) {
    case Wanted::Kind::Address:
        // The request says more than its address: which site it came from decides what goes along with it.
        if (m_wanted.request)
            return WKPageBeginLoad(page(), m_wanted.request.get());
        // A local page may read what lies beside and below it.
        return WKPageBeginLoadOfFile(page(), toWK(url).get(), toWK(url.truncatedForUseAsBase()).get());
    case Wanted::Kind::Reload:
        if (m_end.isNull())
            return WKPageBeginReload(page());
        // The process that is there now, if any, was for what the user asked for since. It has nothing of this page.
        endProcess({ });
        return WKPageBeginReload(page());
    case Wanted::Kind::Item:
        if (auto navigation = WKPageBeginGoingTo(page(), m_wanted.item.get()))
            return navigation;
        // The page has gone on meanwhile, and the history has it no more. Its address is still what the user wants to see.
        m_wanted.kind = Wanted::Kind::Address;
        m_wanted.item = nullptr;
        return ask();
    }
    return nullptr;
}

bool Tab::isLoading() const
{
    return isAwaited() || WKPageIsLoading(page());
}

bool Tab::isSilent() const
{
    return WKPageDoesNotAnswer(page());
}

// One that has shown nothing yet may need long to begin.
bool Tab::doesNotAnswer() const
{
    return m_hasPage && m_end.isNull() && isSilent();
}

// The page that is there has put an end to it.
void Tab::wasLost()
{
    m_navigation = nullptr;
    // Who has gone on in the page does not want the same one once more.
    if (isReloading())
        return leaveRequest();
    ++m_timesLost;
    m_againTimer.startOneShot(0_s);
}

// The user's request is still what the line says, and nothing is under way for it any more.
void Tab::beginAgain()
{
    static constexpr unsigned most = 5, enough = 3;
    if (!isWanted())
        return;
    if (m_timesLost > most) {
        m_navigation = nullptr;
        setTrouble({ "This page did not load"_s, "Something ended the load each time that Boosty began it."_s });
        return changed();
    }
    if (m_timesLost > enough)
        endProcess("It kept Boosty from loading the page that you had asked for."_s);
    begin();
}

// A page that another one opened without an address has nothing that could be loaded.
String Tab::withWayBack(const String& words) const
{
    return WKBackForwardListGetCurrentItem(WKPageGetBackForwardList(page())) ? makeString(words, " Ctrl+R loads it again."_s) : words;
}

// With the words the page has ended; without any there was none, or that has been said.
void Tab::endProcess(const String& words)
{
    if (WKPageGetProcessIdentifier(page()) <= 0)
        return;
    if (m_hasPage && m_end.isNull() && !words.isNull())
        m_end = withWayBack(words);
    m_isEndingProcess = true;
    WKPageTerminate(page());
    m_isEndingProcess = false;
}

void Tab::processIsSilent()
{
    // What is asked for begins without the process of a page that does not answer.
    if (isAwaited() && WKPageStandsInTheWay(page())) {
        ++m_timesLost;
        return beginAgain();
    }
    if (doesNotAnswer() && !isAsked())
        m_client.tell(*this, "This page does not answer. Ctrl+R ends it and loads it again."_s, TabClient::Until::PageAnswers);
    else
        changed();
}

void Tab::takeRequestFrom(const Tab& other)
{
    if (other.m_wanted.request)
        return load(other.m_wanted.request.get());
    load(URL { other.m_wanted.url });
}

void Tab::load(const URL& url)
{
    if (url.protocolIsFile())
        return want({ Wanted::Kind::Address, url });
    load(adoptWK(WKURLRequestCreateWithWKURL(toWK(url).get())).get());
}

void Tab::load(WKURLRequestRef request)
{
    URL url { toString(adoptWK(WKURLRequestCopyURL(request))) };
    // A link carries its source on the request. Keep it even for a file and through a retry in a replacement tab.
    want({ Wanted::Kind::Address, url, WKRetainPtr { request } });
}

void Tab::reload()
{
    // What did not come, or is not here yet, is what the user means.
    if (isWanted()) {
        m_timesLost = 0;
        return begin();
    }
    if (!m_hasPage)
        return;
    URL url { m_lastAddress };
    if (!url.isValid())
        url = aboutBlankURL();
    // Only a replacement tab uses this copy. In this tab the engine reloads the visit itself.
    want({ Wanted::Kind::Reload, url, adoptWK(WKPageCopyRequestForReload(page(), toWK(url).get())) });
}

bool Tab::isOwn(WKNavigationRef navigation) const
{
    return navigation && navigation == m_navigation.get();
}

// The user does not want it any more, or it cannot come: the page that is there is the one that counts.
void Tab::leaveRequest()
{
    if (!isWanted())
        return;
    m_wanted = { };
    m_navigation = nullptr;
    m_againTimer.stop();
    if (m_hasPage && !m_awaitsPicture)
        setCovered(false);
    setTrouble(m_end.isNull() ? Trouble { } : Trouble { "This page has ended"_s, m_end });
}

void Tab::processEnded(const String& words)
{
    bool wasThere = m_hasPage && m_end.isNull();
    if (wasThere)
        m_end = words;
    // With the page that was there goes what was on its way, also when that had a process of its own.
    if (isAwaited() && wasThere) {
        ++m_timesLost;
        m_navigation = nullptr;
        m_againTimer.startOneShot(0_s);
    } else if (isAwaited()) {
        m_navigation = nullptr;
        setTrouble({ "This page did not load"_s, "The process that was to show it came to an end."_s });
    } else if (!isWanted())
        setTrouble({ "This page has ended"_s, m_end });
    changed();
}

void Tab::stop()
{
    WKPageStopLoading(page());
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
    goTo(false);
}

void Tab::goForward()
{
    goTo(true);
}

WKBackForwardListItemRef Tab::awaitedItem() const
{
    return isOnItsWay() && m_wanted.kind == Wanted::Kind::Item ? m_wanted.item.get() : nullptr;
}

// Who presses twice before a page has come wants two steps.
WKRetainPtr<WKBackForwardListItemRef> Tab::itemToGoTo(bool isForward) const
{
    return adoptWK(WKPageCopyItemToGoTo(page(), awaitedItem(), isForward));
}

void Tab::goTo(bool isForward)
{
    auto item = itemToGoTo(isForward);
    if (!item)
        return;
    // The user takes their step back, and the page that they never left stays as it is.
    if (awaitedItem() && WKPageIsStillAt(page(), item.get(), awaitedItem()))
        return stop();
    URL url { toString(adoptWK(WKBackForwardListItemCopyURL(item.get()))) };
    if (!url.isValid())
        url = aboutBlankURL();
    // A replacement tab can need the address even before this tab learns the entry is gone.
    want({ Wanted::Kind::Item, url, adoptWK(WKURLRequestCreateForHistoryFallback(toWK(url).get())), WTF::move(item) });
}

bool Tab::canGoBack() const
{
    return (isAsked() && !isAwaited() && m_hasPage) || itemToGoTo(false);
}

bool Tab::canGoForward() const
{
    return !!itemToGoTo(true);
}

void Tab::pageCame(WKNavigationRef navigation)
{
    // The page that is there may go on by itself while the user's is on its way, or when that one did not load. What the user asked for stays what the
    // line says, until it is here or they do something else.
    bool ownRequest = isOwn(navigation);
    if (ownRequest || isReloading()) {
        m_wanted = { };
        m_navigation = nullptr;
    }
    ++m_pagesSoFar;
    // What the user pressed was the page's before this one.
    m_mayOpen = false;

    m_lastAddress = toString(adoptWK(WKPageCopyCommittedURL(page())));
    setMaker(adoptWK(WKPageCopyOriginOfPage(page())), !ownRequest || !WKPageIsBlankWithoutOpener(page()));

    static constexpr Seconds longest = 300_ms;
    if (!std::exchange(m_hasPage, true) || m_isCovered || !m_trouble.heading.isNull())
        setCovered(true);
    m_coverTimer.startOneShot(longest);
    m_awaitsPicture = true;
    m_end = { };
    if (!isWanted())
        setTrouble({ });
    changed();
}

// Only the engine knows it: a page without a site of its own writes with the origin of whoever made it, and that need not be the page before it.
void Tab::setMaker(WKRetainPtr<WKStringRef>&& origin, bool mayHaveMaker)
{
    URL url { toString(origin.get(), longestShown) };
    if (url.isValid() && !url.host().isEmpty()) {
        auto site = Boosty::shownAddress(url.string()).site;
        m_maker = url.protocolIs("http"_s) ? makeString("http://"_s, site) : WTF::move(site);
    } else if (url.isValid() && url.protocolIsFile())
        m_maker = "a local page"_s;
    else
        m_maker = mayHaveMaker ? "another page"_s : String { };
}

void Tab::failed(WKNavigationRef navigation, WKErrorRef error)
{
    auto words = wordsOf(error);
    if (isOwn(navigation)) {
        // The user's own Escape has left the request before this is heard. So this was the page that is here, and it does not decide that.
        if (words.isNull())
            WKErrorGetErrorCode(error) == kWKErrorCodeCancelled ? wasLost() : leaveRequest();
        else {
            m_navigation = nullptr;
            setTrouble({ "This page did not load"_s, WTF::move(words) });
        }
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
        m_shownAddress = Boosty::shownAddress(m_wanted.url.string());
        // The sign says how the page came that is there, and this one is not.
        m_shownAddress.mark = ShownAddress::Mark::None;
    } else if (!m_hasPage)
        m_shownAddress = { };
    else {
        auto address = toString(adoptWK(WKPageCopyCommittedURL(page())), longestShown + 1);
        if (address.isEmpty() && !m_end.isNull())
            address = m_lastAddress.left(longestShown + 1);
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
    URL url = m_wanted.url;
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

void Tab::pictureWasDamaged()
{
    if (m_awaitsPicture)
        setCovered(true);
}

void Tab::paint(const Picture& picture, int top, const IntRect& rect)
{
    auto* first = picture.pixels + static_cast<size_t>(top) * picture.size.width();
    WKPagePaint(page(), reinterpret_cast<unsigned char*>(first), WKSizeMake(picture.size.width(), picture.size.height() - top),
        WKRectMake(rect.x(), rect.y(), rect.width(), rect.height()));
}

} // namespace Boosty
