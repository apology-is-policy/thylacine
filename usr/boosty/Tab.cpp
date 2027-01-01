#include "config.h"
#include "Tab.h"

#include <WebKit/WKBackForwardListRef.h>
#include <WebKit/WKAuthenticationChallenge.h>
#include <WebKit/WKAuthenticationDecisionListener.h>
#include <WebKit/WKCredential.h>
#include <WebKit/WKErrorRef.h>
#include <WebKit/WKFramePolicyListener.h>
#include <WebKit/WKURLResponse.h>
#include <WebKit/WKNavigationActionRef.h>
#include <WebKit/WKNavigationResponseRef.h>
#include <WebKit/WKContextMenuListener.h>
#include <WebKit/WKHitTestResult.h>
#include <WebKit/WKMutableArray.h>
#include <WebKit/WKPage.h>
#include <WebKit/WKPageContextMenuClient.h>
#include <WebKit/WKPageDragThylacine.h>
#include <WebKit/WKPageFindThylacine.h>
#include <WebKit/WKPageListThylacine.h>
#include <WebKit/WKPageNavigationClient.h>
#include <WebKit/WKPagePrivate.h>
#include <WebKit/WKPagePrivatePlayStation.h>
#include <WebKit/WKPagePrivateThylacine.h>
#include <WebKit/WKPageStateClient.h>
#include <WebKit/WKArray.h>
#include <WebKit/WKFrame.h>
#include <WebKit/WKOpenPanelParametersRef.h>
#include <WebKit/WKPageUIClient.h>
#include <WebKit/WKProtectionSpace.h>
#include <WebKit/WKSecurityOriginRef.h>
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

String toString(WKStringRef string, size_t longest)
{
    if (!string)
        return emptyString();
    static_assert(sizeof(WKChar) == sizeof(char16_t));
    Vector<WKChar> buffer(std::min(WKStringGetLength(string), longest));
    auto length = WKStringGetCharacters(string, buffer.mutableSpan().data(), buffer.size());
    return String { spanReinterpretCast<const char16_t>(buffer.span().first(length)) };
}

String toString(WKRetainPtr<WKURLRef>&& url, size_t longest)
{
    return url ? toString(adoptWK(WKURLCopyString(url.get())).get(), longest) : emptyString();
}

static WKRetainPtr<WKStringRef> toWK(const String& string)
{
    return adoptWK(WKStringCreateWithUTF8CString(string.utf8().data()));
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
        // A page that has asked something waits, and gives no answer to anything else.
        if (!m_sheet)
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

    WKPageNavigationClientV3 navigationClient { };
    navigationClient.base.version = 3;
    navigationClient.base.clientInfo = this;
    navigationClient.decidePolicyForNavigationAction = [](WKPageRef pageRef, WKNavigationActionRef action, WKFramePolicyListenerRef listener, WKTypeRef, const void* info) {
        auto& tab = from(info);
        if (WKNavigationActionShouldPerformDownload(action)) {
            auto request = adoptWK(WKNavigationActionCopyRequest(action));
            if (URL url { toString(adoptWK(WKURLRequestCopyURL(request.get()))) }; !url.protocolIsFile())
                return WKFramePolicyListenerUse(listener); // the engine makes a download of it
            WKFramePolicyListenerIgnore(listener);
            return tab.m_client.tell(tab, "This file is on this computer already."_s);
        }
        auto type = WKNavigationActionGetNavigationType(action);
        if (type == kWKFrameNavigationTypeFormResubmitted) {
            return tab.askAboutPage({ "This page was the answer to a form."_s, { }, "To see it again, the form has to be sent again, and what it did may happen a second time."_s, { }, "Send again"_s, "Not now"_s, false,
                [listener = WKRetainPtr { listener }, action = WKRetainPtr { action }, &tab](Answer&& answer) {
                    if (answer.isYes)
                        return WKFramePolicyListenerUse(listener.get());
                    WKFramePolicyListenerIgnore(listener.get());
                    // The user's way back ends here, and no page has put an end to it. When a page itself went back, its user may want something else.
                    if (WKNavigationActionIsOf(action.get(), tab.m_navigation.get()))
                        tab.leaveRequest();
                } }, !WKNavigationActionIsOf(action, tab.m_navigation.get()));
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
        auto what = adoptWK(WKNavigationResponseCopyResponse(response));
        if (WKNavigationResponseCanShowMIMEType(response) && !WKURLResponseIsAttachment(what.get()))
            return WKFramePolicyListenerUse(listener);
        if (URL url { toString(adoptWK(WKURLResponseCopyURL(what.get()))) }; !url.protocolIsFile())
            return WKFramePolicyListenerDownload(listener);
        WKFramePolicyListenerIgnore(listener);
        auto& tab = from(info);
        tab.m_client.tell(tab, "Boosty cannot show a file of this kind."_s);
    };
    navigationClient.navigationActionDidBecomeDownload = [](WKPageRef, WKNavigationActionRef, WKDownloadRef download, const void* info) {
        auto& tab = from(info);
        tab.m_client.fileComes(tab, download);
    };
    navigationClient.navigationResponseDidBecomeDownload = [](WKPageRef, WKNavigationResponseRef, WKDownloadRef download, const void* info) {
        auto& tab = from(info);
        tab.m_client.fileComes(tab, download);
    };
    navigationClient.didReceiveAuthenticationChallenge = [](WKPageRef, WKAuthenticationChallengeRef challenge, const void* info) {
        from(info).askForLogin(challenge);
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
    WKPageSetConnectionWaitCallback(page(), [](const void* info) {
        auto& tab = from(info);
        tab.m_client.tell(tab, "Waiting for a connection."_s);
    }, this);
    WKPageSetFormRefusedCallback(page(), [](const void* info) {
        auto& tab = from(info);
        tab.m_client.tell(tab, "Boosty did not send the form again: this page may not have its files any more."_s);
    }, this);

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

    WKPageUIClientV7 uiClient { };
    uiClient.base.version = 7;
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
    uiClient.runJavaScriptAlert = [](WKPageRef, WKStringRef words, WKFrameRef frame, WKSecurityOriginRef origin, WKPageRunJavaScriptAlertResultListenerRef listener, const void* info) {
        from(info).askForPage(frame, origin, words, { { }, { }, { }, { }, "Go on"_s, { }, false, [listener = WKRetainPtr { listener }](Answer&&) {
            WKPageRunJavaScriptAlertResultListenerCall(listener.get());
        } });
    };
    uiClient.runJavaScriptConfirm = [](WKPageRef, WKStringRef words, WKFrameRef frame, WKSecurityOriginRef origin, WKPageRunJavaScriptConfirmResultListenerRef listener, const void* info) {
        from(info).askForPage(frame, origin, words, { { }, { }, { }, { }, "Yes"_s, "No"_s, false, [listener = WKRetainPtr { listener }](Answer&& answer) {
            WKPageRunJavaScriptConfirmResultListenerCall(listener.get(), answer.isYes);
        } });
    };
    uiClient.runJavaScriptPrompt = [](WKPageRef, WKStringRef words, WKStringRef text, WKFrameRef frame, WKSecurityOriginRef origin, WKPageRunJavaScriptPromptResultListenerRef listener, const void* info) {
        from(info).askForPage(frame, origin, words, { { }, { }, { }, { { { }, toString(text, longestShown), false } }, "Send"_s, "Send nothing"_s, false, [listener = WKRetainPtr { listener }](Answer&& answer) {
            // Null is what a page gets that was refused, and not the empty text.
            WKPageRunJavaScriptPromptResultListenerCall(listener.get(), answer.isYes ? toWK(answer.fields[0]).get() : nullptr);
        } });
    };
    // The page's own words for it are not shown: no user ever knew whose they were.
    uiClient.runBeforeUnloadConfirmPanel = [](WKPageRef, WKStringRef, WKFrameRef, WKPageRunBeforeUnloadConfirmPanelResultListenerRef listener, const void* info) {
        auto& tab = from(info);
        tab.ask({ "This page may hold something that you have not saved."_s, { }, { }, { }, "Leave it"_s, "Stay"_s, false, [listener = WKRetainPtr { listener }, &tab](Answer&& answer) {
            // Only the user holds a page. When nobody could be asked, for the page asks too much already, or it has gone on or ended meanwhile, it is left.
            bool isHeld = answer.isGiven && !answer.isYes;
            if (isHeld) {
                // What it was to be left for is not wanted any more, or it would be begun again.
                tab.m_isClosing = false;
                tab.leaveRequest();
            }
            WKPageRunBeforeUnloadConfirmPanelResultListenerCall(listener.get(), !isHeld);
        } });
    };
    uiClient.runOpenPanel = [](WKPageRef, WKFrameRef frame, WKOpenPanelParametersRef parameters, WKOpenPanelResultListenerRef listener, const void* info) {
        auto& tab = from(info);
        auto who = tab.nameOf(toString(adoptWK(WKFrameCopyURL(frame)), longestShown + 1), WKFrameIsMainFrame(frame));
        tab.askForFile({ who.begins(), WKOpenPanelParametersGetAllowsMultipleFiles(parameters), tab.m_pagesSoFar, WKRetainPtr { listener } }, "~/"_s, { });
    };
    uiClient.close = [](WKPageRef, const void* info) {
        auto& tab = from(info);
        tab.m_client.tabAsksToClose(tab);
    };
    WKPageSetPageUIClient(page(), &uiClient.base);

    WKPageListClient listClient { };
    listClient.info = this;
    listClient.show = [](WKPageRef, WKRect rect, const WKListItem* items, size_t count, int32_t chosen, const void* info) {
        Vector<MenuItem> list;
        for (auto& item : unsafeMakeSpan(items, count)) {
            auto label = toString(item.label);
            // The engine writes what stands below a heading further in.
            list.append({ oneLine(label), !(item.flags & kWKListItemIsDisabled), !!(item.flags & kWKListItemIsHeading), !!(item.flags & kWKListItemIsSeparator), label.startsWith("    "_s) });
        }
        auto& tab = from(info);
        tab.m_client.pageOffers(tab, WTF::move(list), chosen, { static_cast<int>(rect.origin.x), static_cast<int>(rect.origin.y), static_cast<int>(rect.size.width), static_cast<int>(rect.size.height) });
    };
    listClient.hide = [](WKPageRef, const void* info) {
        auto& tab = from(info);
        tab.m_client.pageTakesBack(tab);
    };
    WKPageSetListClient(page(), &listClient);

    WKPageDragClient dragClient { };
    dragClient.info = this;
    dragClient.begins = [](WKPageRef, const void* pixels, size_t bytesPerRow, WKSize size, WKPoint hotspot, const void* info) {
        Dragged dragged { { }, { static_cast<int>(size.width), static_cast<int>(size.height) }, { static_cast<int>(hotspot.x), static_cast<int>(hotspot.y) } };
        for (int row = 0; pixels && row < dragged.size.height(); ++row)
            dragged.points.append(unsafeMakeSpan(reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(pixels) + row * bytesPerRow), dragged.size.width()));
        auto& tab = from(info);
        tab.m_client.dragBegins(tab, WTF::move(dragged));
    };
    dragClient.looks = [](WKPageRef, bool isTaken, const void* info) {
        auto& tab = from(info);
        tab.m_client.dragLooks(tab, isTaken);
    };
    WKPageSetDragClient(page(), &dragClient);

    WKPageContextMenuClientV4 menuClient { };
    menuClient.base.version = 4;
    menuClient.base.clientInfo = this;
    menuClient.getContextMenuFromProposedMenuAsync = [](WKPageRef, WKArrayRef, WKContextMenuListenerRef listener, WKHitTestResultRef facts, WKTypeRef, const void* info) {
        // None of the engine's: their words, and what they do, come from the page's process.
        WKContextMenuListenerUseContextMenuItems(listener, adoptWK(WKMutableArrayCreate()).get());
        auto& tab = from(info);
        auto link = toString(adoptWK(WKHitTestResultCopyAbsoluteLinkURL(facts)));
        tab.m_client.menuWasAsked(tab, link.isEmpty() ? String { } : link, WKHitTestResultIsContentEditable(facts));
    };
    WKPageSetPageContextMenuClient(page(), &menuClient.base);

    WKPageSetFoundWordsCallback(page(), [](WKPageRef, WKStringRef words, uint32_t count, int32_t index, const void* info) {
        auto& tab = from(info);
        tab.m_client.wordsWereFound(tab, toString(words), count, index);
    }, this);
}

void Tab::ask(Question&& question)
{
    if (m_sheet) {
        // A server wait has its own promised place even if four other
        // questions arrived while the server was thinking.
        size_t count = m_sheet->question().outlivesPage == question.outlivesPage;
        for (auto& waiting : m_questions)
            count += waiting.outlivesPage == question.outlivesPage;
        if (count >= (question.outlivesPage ? mostDownloadQuestions : mostQuestions)) {
            if (question.outlivesPage)
                tellOfFile("Eight files are waiting already, so Boosty has refused this file."_s);
            else if (question.files)
                tellOfFile("Four questions are waiting already, so Boosty has refused this file."_s);
            return question.answer({ });
        }
        m_questions.append(WTF::move(question));
        return;
    }
    m_sheet = makeUnique<Sheet>(WTF::move(question));
    changed();
}

// Which website the page is of, the browser knows. Whose a frame in it is, only the page's process has said: so the page's name stands with it.
Tab::Name Tab::nameOf(const String& address, bool isPage) const
{
    auto page = siteOf(m_lastAddress);
    bool isLocal = page.isEmpty() && URL { m_lastAddress }.protocolIsFile();
    auto place = !page.isEmpty() ? page : isLocal ? "a local page"_str : m_maker.isEmpty() ? "a page without an address"_str : makeString("a page made by "_s, m_maker);
    if (isPage)
        return { place, false };
    auto site = siteOf(address);
    if (!site.isEmpty() ? site == page : isLocal && URL { address }.protocolIsFile())
        return { place, false };
    return { makeString(site.isEmpty() ? "something in "_str : makeString(site, ", in "_s), page.isEmpty() ? ""_s : "a page of "_s, place), !site.isEmpty() };
}

String Tab::Name::begins() const
{
    auto words = isInside ? makeString(name, ',') : name;
    // The name of a website stays as it is.
    bool isOurs = words.startsWith("a page "_s) || words.startsWith("a local page"_s) || words.startsWith("something "_s);
    return isOurs ? makeString(toASCIIUpper(words[0]), StringView { words }.substring(1)) : words;
}

void Tab::askForPage(WKFrameRef frame, WKSecurityOriginRef origin, WKStringRef words, Question&& question)
{
    question.who = makeString(nameOf(toString(adoptWK(WKSecurityOriginCopyToString(origin)).get(), longestShown + 1), WKFrameIsMainFrame(frame)).begins(), " says"_s);
    question.words = toString(words, longestShown);
    askAboutPage(WTF::move(question));
}

void Tab::askAboutPage(Question&& question, bool ofPage)
{
    if (!ofPage)
        return ask(WTF::move(question));
    if (m_isPageSilenced)
        return question.answer({ });
    question.maySilence = ++m_questionsOfPage > 1;
    question.isOfPage = true;
    ask(WTF::move(question));
}

void Tab::tellOfFile(const String& words)
{
    if (m_isVisible)
        m_client.tell(*this, words, TabClient::Until::UserActsEvenAfterClose);
    else
        m_fileNotice = words;
}

void Tab::keepFileNotice(const String& words)
{
    // A newer notice already kept for this tab takes precedence.
    if (m_fileNotice.isNull())
        m_fileNotice = words;
}

void Tab::askAboutDownload(Question&& question, bool samePage)
{
    question.outlivesPage = true;
    if (samePage) {
        if (m_isPageSilenced)
            tellOfFile("You wanted no more questions from this page, so its file is not saved."_s);
        return askAboutPage(WTF::move(question));
    }
    question.pageEnded(++m_earlierQuestions > 1);
    ask(WTF::move(question));
}

// Only a file question can move. Its answer belongs to Downloads, never to the old tab.
// Publish the entire queue before any answer can go back to the window.
void Tab::takeFileQuestionsFrom(Tab& old)
{
    Deque<Question> staying;
    auto receive = [&](Question&& question) {
        question.pageEnded(++m_earlierQuestions > 1);
        if (m_sheet)
            m_questions.append(WTF::move(question));
        else
            m_sheet = makeUnique<Sheet>(WTF::move(question));
    };
    if (old.m_sheet && old.m_sheet->question().outlivesPage) {
        receive(old.m_sheet->takeFileQuestion());
        old.m_sheet = nullptr;
    }
    while (!old.m_questions.isEmpty()) {
        auto question = old.m_questions.takeFirst();
        if (question.outlivesPage)
            receive(WTF::move(question));
        else
            staying.append(WTF::move(question));
    }
    old.m_questions = WTF::move(staying);
    changed();
}

void Tab::askForLogin(WKAuthenticationChallengeRef challenge)
{
    auto* space = WKAuthenticationChallengeGetProtectionSpace(challenge);
    auto* listener = WKAuthenticationChallengeGetDecisionListener(challenge);
    // A certificate that proves nothing comes this way too, and there any answer but this one is the leave to go on without a proof.
    switch (WKProtectionSpaceGetAuthenticationScheme(space)) {
    case kWKProtectionSpaceAuthenticationSchemeDefault:
    case kWKProtectionSpaceAuthenticationSchemeHTTPBasic:
    case kWKProtectionSpaceAuthenticationSchemeHTTPDigest:
    case kWKProtectionSpaceAuthenticationSchemeNTLM:
    case kWKProtectionSpaceAuthenticationSchemeNegotiate:
        break;
    default:
        return WKAuthenticationDecisionListenerRejectProtectionSpaceAndContinue(listener);
    }
    static constexpr int mostTimes = 3;
    auto times = WKAuthenticationChallengeGetPreviousFailureCount(challenge);
    if (times >= mostTimes)
        return WKAuthenticationDecisionListenerRejectProtectionSpaceAndContinue(listener);
    bool isSecure = WKProtectionSpaceGetReceivesCredentialSecurely(space), isProxy = WKProtectionSpaceGetIsProxy(space);
    auto host = Boosty::shownAddress(makeString(isSecure ? "https://"_s : "http://"_s, toString(adoptWK(WKProtectionSpaceCopyHost(space)).get(), longestShown), ':', WKProtectionSpaceGetPort(space))).site;
    auto realm = toString(adoptWK(WKProtectionSpaceCopyRealm(space)).get(), 200);
    // A login has no navigation ID. Keep the requested page's login even if an old page can also ask in that interval.
    askAboutPage({ makeString(isProxy ? "The proxy "_s : ""_s, host, " wants to know who you are"_s), realm.isEmpty() ? String { } : makeString(u"It calls this place \u201C"_str, realm, u"\u201D."_str),
        times ? "It did not take that name and password."_s : isSecure ? String { } : String { "Name and password travel unencrypted: others may read them on the way."_s },
        { { "Name"_s, { }, false }, { "Password"_s, { }, true } }, "Send"_s, "Send nothing"_s, false, [listener = WKRetainPtr { listener }](Answer&& answer) {
            if (!answer.isYes)
                return WKAuthenticationDecisionListenerRejectProtectionSpaceAndContinue(listener.get());
            auto credential = adoptWK(WKCredentialCreate(toWK(answer.fields[0]).get(), toWK(answer.fields[1]).get(), kWKCredentialPersistenceForSession));
            WKAuthenticationDecisionListenerUseCredential(listener.get(), credential.get());
        } }, !isAwaited());
}

void Tab::giveFiles(const Wish& wish)
{
    Vector<WKRetainPtr<WKURLRef>> urls;
    for (auto& path : wish.paths)
        urls.append(toWK(URL::fileURLWithFileSystemPath(path)));
    Vector<WKTypeRef> items;
    for (auto& url : urls)
        items.append(url.get());
    m_pageWithFiles = m_pagesSoFar;
    WKOpenPanelResultListenerChooseFiles(wish.listener.get(), adoptWK(WKArrayCreate(items.mutableSpan().data(), items.size())).get(), adoptWK(WKArrayCreate(nullptr, 0)).get());
}

void Tab::askForFile(Wish&& wish, const String& text, const String& warning)
{
    // The page that wanted it has gone.
    if (wish.page != m_pagesSoFar)
        return WKOpenPanelResultListenerCancel(wish.listener.get());
    if (!m_chooser)
        m_chooser = makeUnique<Chooser>([this] { changed(); });
    bool hasSome = !wish.paths.isEmpty();
    Question question { makeString(wish.who, wish.takesMore ? " wants files of yours"_s : " wants a file of yours"_s),
        hasSome ? makeString("Chosen: "_s, wish.names, wish.paths.size() == 1 ? ". Enter alone gives it to the page."_s : ". Enter alone gives them to the page."_s) : "The page gets a copy and the file's name, and not where it lies."_str,
        warning, { { "File"_s, text, false, true } }, hasSome ? "Go on"_s : "Give it"_s, "Give nothing"_s, false, [this, wish = WTF::move(wish), offered = warning.isNull() ? text : String { }](Answer&& answer) mutable {
            if (!answer.isYes)
                return WKOpenPanelResultListenerCancel(wish.listener.get());
            auto words = answer.fields[0];
            if ((words.isEmpty() || words == offered) && !wish.paths.isEmpty())
                return giveFiles(wish);
            m_chooser->give(words, [this, wish = WTF::move(wish), words](Chooser::Given&& given) mutable {
                if (given.path.isNull())
                    return askForFile(WTF::move(wish), words, given.trouble);
                wish.paths.append(given.path);
                auto name = oneLine(words.substring(words.reverseFind('/') + 1));
                wish.names = wish.names.isNull() ? name : makeString(wish.names, ", "_s, name);
                if (wish.page != m_pagesSoFar)
                    return WKOpenPanelResultListenerCancel(wish.listener.get());
                if (!wish.takesMore)
                    return giveFiles(wish);
                auto end = words.reverseFind('/');
                askForFile(WTF::move(wish), end == notFound ? "~/"_str : words.left(end + 1), { });
            });
            RunLoop::mainSingleton().dispatchAfter(500_ms, [this, chooser = WeakPtr { *m_chooser }] {
                if (chooser && chooser->isCopying())
                    m_client.tell(*this, "Boosty makes a copy of the file for the page."_s);
            });
        }, *m_chooser };
    ask(WTF::move(question));
}

void Tab::answered()
{
    // The answer goes out with the box, after the next question has its place.
    auto done = std::exchange(m_sheet, m_questions.isEmpty() ? nullptr : makeUnique<Sheet>(m_questions.takeFirst()));
    bool page = done->silencesPage();
    if (!page && !done->silencesEarlierFiles())
        return changed();

    // The answer can remove its own record or call back into this tab.
    // Mark the waiting group and take its numbers before giving any answer.
    if (page)
        m_isPageSilenced = true;
    auto marked = m_client.silenceFiles(number(), page ? 0 : done->question().downloadNumber);
    changed();
    done = nullptr;
    refuseWaiting([&](auto& question) {
        return (page && question.isOfPage) || (question.downloadNumber && marked.contains(question.downloadNumber));
    });
    changed();
}

// The one that is there and those that wait, each only when it is meant. An answer may lead back here, so everything has its place before the first is given.
void Tab::refuseWaiting(const Function<bool(const Question&)>& isMeant)
{
    Deque<Question> refused, kept;
    while (!m_questions.isEmpty()) {
        auto question = m_questions.takeFirst();
        (isMeant(question) ? refused : kept).append(WTF::move(question));
    }
    m_questions = WTF::move(kept);
    std::unique_ptr<Sheet> done;
    if (m_sheet && isMeant(m_sheet->question()))
        done = std::exchange(m_sheet, m_questions.isEmpty() ? nullptr : makeUnique<Sheet>(m_questions.takeFirst()));
    done = nullptr;
    while (!refused.isEmpty())
        refused.takeFirst().answer({ });
}

// Nobody is there any more to whom an answer would be one. What the user is asked about a file goes on without the page that it came from.
void Tab::dropQuestions(End end)
{
    if (end == End::TabClosed)
        return refuseWaiting([](auto&) { return true; });

    // A crash or sleep ends the visit, but no new page needs room yet.
    // Count each surviving question only on its first change of group.
    m_client.pageEnded(*this, end == End::NewPage);
    m_questionsOfPage = 0;
    m_isPageSilenced = false;
    if (m_sheet && m_sheet->question().outlivesPage && m_sheet->question().isOfPage)
        m_sheet->pageEnded(++m_earlierQuestions > 1);
    for (auto& question : m_questions) {
        if (question.outlivesPage && question.isOfPage)
            question.pageEnded(++m_earlierQuestions > 1);
    }
    refuseWaiting([](auto& question) { return !question.outlivesPage; });
}

bool Tab::mayClose()
{
    // Whoever says it twice means it.
    if (std::exchange(m_isClosing, true) || !m_hasPage || m_isAsleep || doesNotAnswer())
        return true;
    // The engine closes the page by itself when no answer comes in time.
    return WKPageTryClose(page());
}

Tab::~Tab()
{
    dropQuestions(End::TabClosed);
    WKPageSetConnectionWaitCallback(page(), nullptr, nullptr);
    WKPageSetFormRefusedCallback(page(), nullptr, nullptr);
    WKPageSetFoundWordsCallback(page(), nullptr, nullptr);
    WKPageSetListClient(page(), nullptr);
    WKPageSetDragClient(page(), nullptr);
    WKPageSetPageContextMenuClient(page(), nullptr);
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
    dropQuestions(End::Process);
    m_isEndingProcess = true;
    WKPageTerminate(page());
    m_isEndingProcess = false;
}

int Tab::processIdentifier() const
{
    return WKPageGetProcessIdentifier(page());
}

bool Tab::wasRecentlyVisible(MonotonicTime when) const
{
    return m_isVisible || (m_hasBeenVisible && when - m_lastSeen < 30_s);
}

bool Tab::maySleep() const
{
    if (m_isVisible || m_sheet || !m_hasPage || m_isAsleep || isAsked() || isAwaited() || !m_trouble.heading.isNull() || m_client.awaitsFile(number()))
        return false;
    // One that is still loading is about to show what its user waits for. One that never comes to an end is not.
    static constexpr Seconds longestLoad = 30_s;
    if (WKPageIsLoading(page()) && MonotonicTime::now() - std::max(m_lastSeen, m_cameAt) < longestLoad)
        return false;
    // The engine brings back what stands in the plain fields of a form, and nothing else that a user may have written.
    if (isWrittenIn())
        return false;
    // What came as the answer to a form would have to be asked for with the form again.
    if (WKPageIsPlayingAudio(page()) || WKPageAnsweredForm(page()))
        return false;
    // A file that its user has given it is known to its process alone.
    if ((m_pageWithFiles && m_pageWithFiles == m_pagesSoFar) || (m_chooser && m_chooser->isCopying()))
        return false;
    // A page that another one has written, or made out of its own memory, is nowhere else.
    URL address { toString(adoptWK(WKPageCopyCommittedURL(page()))) };
    return address.protocolIsInHTTPFamily() || address.protocolIsFile();
}

void Tab::fallAsleep()
{
    m_nameAsleep = name();
    m_isAsleep = true;
    endProcess("Boosty had put it aside to have room for others."_s);
    setCovered(true);
    changed();
}

// The engine saved the page's place and the words in its forms when it was seen last, and brings them back with the page.
void Tab::wake()
{
    if (m_isAsleep && !isLoading())
        reload();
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
    m_wasUsed = true;
    if (url.protocolIsFile())
        return want({ Wanted::Kind::Address, url });
    load(adoptWK(WKURLRequestCreateWithWKURL(toWK(url).get())).get());
}

void Tab::loadBehind(Number from, WKURLRequestRef request)
{
    m_linkedFrom = from;
    load(request);
}

void Tab::load(WKURLRequestRef request)
{
    URL url { toString(adoptWK(WKURLRequestCopyURL(request))) };
    // A link carries its source on the request. Keep it even for a file and through a retry in a replacement tab.
    want({ Wanted::Kind::Address, url, WKRetainPtr { request } });
}

void Tab::reload()
{
    m_wasUsed = true;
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
    setTrouble(troubleOfEnd());
}

Tab::Trouble Tab::troubleOfEnd() const
{
    if (m_end.isNull())
        return { };
    return { m_isAsleep ? "This page is not loaded"_s : "This page has ended"_s, m_end };
}

void Tab::processEnded(const String& words)
{
    dropQuestions(End::Process);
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
    m_wasUsed = true;
    WKPageStopLoading(page());
    leaveRequest();
    changed();
}

void Tab::goBack()
{
    m_wasUsed = true;
    // Behind what did not load lies the page that is there.
    if (isAsked() && !isAwaited() && m_hasPage) {
        leaveRequest();
        return changed();
    }
    goTo(false);
}

void Tab::goForward()
{
    m_wasUsed = true;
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
    m_cameAt = MonotonicTime::now();
    dropQuestions(End::NewPage);
    m_isClosing = false;
    m_isAsleep = false;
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
    auto address = toString(origin.get(), longestShown + 1);
    URL url { address };
    if (auto site = siteOf(address); !site.isEmpty())
        m_maker = url.protocolIs("http"_s) ? makeString("http://"_s, site) : WTF::move(site);
    else if (url.isValid() && url.protocolIsFile())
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

    bool isItself = !isAsked() || m_wanted.kind == Wanted::Kind::Reload;
    m_name = m_isAsleep && isItself ? m_nameAsleep : isAsked() ? String { } : oneLine(toString(adoptWK(WKPageCopyTitle(page())).get(), longestTitle));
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
    if (std::exchange(m_isVisible, isVisible) != isVisible || isFirst) {
        if (!isFirst)
            m_lastSeen = MonotonicTime::now();
        if (isVisible)
            m_hasBeenVisible = true;
        WKViewSetVisible(m_view.get(), isVisible);
        if (isVisible && !m_fileNotice.isNull())
            tellOfFile(takeFileNotice());
    }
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

void Tab::lookFor(const String& words, bool isBackwards, unsigned most)
{
    if (words.isEmpty())
        WKPageHideFindUI(page());
    else
        WKPageFindWords(page(), toWK(words).get(), most, isBackwards);
}

} // namespace Boosty
