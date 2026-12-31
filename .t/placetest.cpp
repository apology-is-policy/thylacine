// These questions also compile alone with -std=c++20 -fsyntax-only and Shared/thylacine on the include path.
#include "WorkerOwnership.h"
#include "RequestSite.h"

namespace RequestSiteTests {

struct Host {
    int value;
    constexpr bool isEmpty() const { return !value; }
};
struct Address {
    int name;
    int site;
    constexpr Host host() const { return { name }; }
};
struct Domain {
    int value;
    constexpr explicit Domain(Address address) : value(address.site) { }
    constexpr bool operator==(const Domain&) const = default;
    constexpr bool matches(Address address) const { return value == address.name; }
};

using WebKit::sameRequestSite;
constexpr Address left { 1, 3 }, right { 2, 3 }, other { 4, 4 }, empty { 0, 0 }, embedded { 0, 4 };
static_assert(sameRequestSite<Domain>(left, right));
static_assert(sameRequestSite<Domain>(right, left));
static_assert(!sameRequestSite<Domain>(left, other));
static_assert(!sameRequestSite<Domain>(other, left));
static_assert(sameRequestSite<Domain>(empty, empty));
static_assert(sameRequestSite<Domain>(embedded, other));
static_assert(!sameRequestSite<Domain>(other, embedded));

using WebKit::mayCheckHTTPSUpgrade;
static_assert(mayCheckHTTPSUpgrade<Domain>(left, left));
static_assert(mayCheckHTTPSUpgrade<Domain>(left, right));
static_assert(!mayCheckHTTPSUpgrade<Domain>(left, other));
static_assert(!mayCheckHTTPSUpgrade<Domain>(other, empty));
static_assert(!mayCheckHTTPSUpgrade<Domain>(embedded, other));
static_assert(!mayCheckHTTPSUpgrade<Domain>(empty, empty));

} // namespace RequestSiteTests

namespace WorkerOwnershipTests {

using namespace WebKit::WorkerOwnership;

struct Worker {
    unsigned identifier;
    constexpr unsigned webProcessIdentifier() const { return identifier; }
};

struct Load {
    Worker requester;
    constexpr const Worker& connectionToWebProcess() const { return requester; }
};

constexpr Worker owner { 7 };
constexpr const Worker* disconnected = nullptr;
static_assert(mayUseNavigationPreload(&owner, Load { { 7 } }));
static_assert(!mayUseNavigationPreload(&owner, Load { { 8 } }));
static_assert(!mayUseNavigationPreload(disconnected, Load { { 7 } }));

struct Domain {
    unsigned value;
    constexpr bool isEmpty() const { return !value; }
    constexpr bool operator==(const Domain&) const = default;
};

struct Site {
    Domain name;
    constexpr Domain domain() const { return name; }
};

struct Process {
    bool local;
    bool committed;
    struct Grants { Site second[2]; } grants;
    constexpr const Grants& allowedFirstPartiesForCookiesData() const { return grants; }
    constexpr bool hasCommittedAnyProvisionalLoads() const { return committed; }
    constexpr const Process& localPlace() const { return *this; }
    constexpr bool isGiven() const { return local; }
};

constexpr Domain here { 1 }, elsewhere { 2 }, empty { 0 };
constexpr Process process(bool local, bool committed, Domain first, Domain second)
{
    return { local, committed, { { Site { first }, Site { second } } } };
}

constexpr auto oneSite = process(false, true, here, empty);
static_assert(mayRunWorkersOfSite(oneSite, here));
static_assert(!mayRunWorkersOfSite(oneSite, elsewhere));
static_assert(!mayRunWorkersOfSite(process(true, true, here, empty), here));
static_assert(!mayRunWorkersOfSite(process(false, true, here, elsewhere), here));
static_assert(!mayRunWorkersOfSite(process(false, true, elsewhere, here), here));
static_assert(mayRunWorkersOfSite(process(false, false, empty, empty), here));
static_assert(!mayRunWorkersOfSite(process(false, true, empty, empty), here));
static_assert(!mayRunWorkersOfSite(process(false, false, elsewhere, empty), here));

struct Key { Domain first; unsigned second; };
struct Shared {
    bool fetched;
    Domain domain;
    struct Result { struct Policy { unsigned value; } crossOriginEmbedderPolicy; } result;
    bool connected;
    constexpr bool didFinishFetching() const { return fetched; }
    constexpr Domain topRegistrableDomain() const { return domain; }
    constexpr const Result& fetchResult() const { return result; }
    constexpr bool contextConnection() const { return connected; }
};
constexpr Key pending { here, 1 };
static_assert(waitsForSharedHost(Shared { true, here, { { 1 } }, false }, pending));
static_assert(!waitsForSharedHost(Shared { false, here, { { 1 } }, false }, pending));
static_assert(!waitsForSharedHost(Shared { true, elsewhere, { { 1 } }, false }, pending));
static_assert(!waitsForSharedHost(Shared { true, here, { { 2 } }, false }, pending));
static_assert(!waitsForSharedHost(Shared { true, here, { { 1 } }, true }, pending));

} // namespace WorkerOwnershipTests

#ifdef EACH
// Put behind the rule and its faulty copies by placetest.sh.
#include "OwnOrigin.h"
#include "SizeInMemory.h"
#include <WebCore/MessagePortChannelRegistry.h>
#include <WebCore/PublicSuffixStore.h>
#include <WebCore/RegistrableDomain.h>
#include <array>
#include <cstdio>
#include <wtf/MainThread.h>

static unsigned wrongSiteAnswers()
{
    using namespace WebCore;
    unsigned wrong = 0;
    auto check = [&](bool ok, const char* name) {
        if (!ok) {
            printf("PLACE wrong site: %s\n", name);
            ++wrong;
        }
    };
    auto site = [&](const char* host, const char* expected) {
        URL url { makeString("https://"_s, String::fromUTF8(host), '/') };
        RegistrableDomain result { url };
        check(url.isValid() && url.host() == String::fromUTF8(host) && result.string() == String::fromUTF8(expected), host);
        return result;
    };
    check(site("example.com.", "example.com.") == site("a.example.com.", "example.com."), "com siblings with dot");
    check(site("example.com", "example.com") == site("a.example.com", "example.com"), "com siblings");
    auto a = site("a.co.uk.", "a.co.uk.");
    auto plain = site("a.co.uk", "a.co.uk");
    check(a != site("b.co.uk.", "b.co.uk."), "co.uk siblings with dot");
    check(plain != site("b.co.uk", "b.co.uk"), "co.uk siblings");
    check(a == site("x.a.co.uk.", "a.co.uk."), "co.uk child with dot");
    check(plain == site("x.a.co.uk", "a.co.uk"), "co.uk child");
    check(a != site("co.uk.", "co.uk."), "public suffix with dot");
    check(plain != site("co.uk", "co.uk"), "public suffix");
    check(a != plain, "different final dots");
    check(site("a.github.io.", "a.github.io.") != site("b.github.io.", "b.github.io."), "private suffix with dot");
    check(site("a.github.io", "a.github.io") != site("b.github.io", "b.github.io"), "private suffix");
    check(site("localhost.", "localhost.") != site("localhost", "localhost"), "localhost");

    auto same = [](const URL& a, const URL& b) { return WebKit::sameRequestSite<RegistrableDomain>(a, b); };
    URL first { "http://a.example.com/a"_s }, second { "https://b.example.com:8443/b"_s };
    URL suffix { "https://co.uk/"_s }, below { "https://a.co.uk/"_s };
    check(same(first, second) && same(second, first), "request siblings");
    check(!same(suffix, below) && !same(below, suffix), "request domains");
    auto upgrade = [](const URL& url, const URL& top) { return WebKit::mayCheckHTTPSUpgrade<RegistrableDomain>(url, top); };
    check(upgrade(first, second), "page site for upgrade");
    URL nextHop { "http://www.example.org/after"_s };
    check(!upgrade(nextHop, first) && upgrade(nextHop, nextHop), "new first party on a main-page redirect");
    check(!upgrade(suffix, below) && !upgrade(below, suffix), "distinct upgrade sites");
    check(!upgrade(first, URL { }) && !upgrade(URL { }, first), "no upgrade site");
    std::array addresses { URL { }, URL { "file:///a"_s }, URL { "data:,a"_s }, URL { "blob:https://a.example.com/id"_s }, URL { "blob:null/id"_s }, first };
    // Rows and columns follow addresses. Only a left-hand blob supplies its embedded origin.
    constexpr bool expected[][6] = {
        { true, true, true, true, true, false }, // empty
        { true, true, true, true, true, false }, // file
        { true, true, true, true, true, false }, // data
        { false, false, false, false, false, true }, // blob with a website
        { true, true, true, true, true, false }, // blob with an opaque origin
        { false, false, false, false, false, true }, // website
    };
    for (size_t i = 0; i < addresses.size(); ++i) {
        for (size_t j = 0; j < addresses.size(); ++j)
            check(same(addresses[i], addresses[j]) == expected[i][j], "request site table");
    }

    auto& store = PublicSuffixStore::singleton();
    check(store.isPublicSuffix("co.uk."_s) && store.isPublicSuffix("co.uk"_s), "direct suffix");
    check(store.isPublicSuffix(".co.uk."_s) && store.isPublicSuffix(".co.uk"_s), "cookie domain");
    check(!store.isPublicSuffix("a.co.uk."_s) && !store.isPublicSuffix(".a.co.uk."_s), "registrable domain");
    check(store.topPrivatelyControlledDomain("co.uk."_s).isEmpty(), "bare suffix");
    check(store.topPrivatelyControlledDomain(".a.co.uk."_s) == "a.co.uk."_s, "cookie site");
    check(store.topPrivatelyControlledDomain("127.0.0.1"_s) == "127.0.0.1"_s, "IPv4");
    check(store.topPrivatelyControlledDomain("::1"_s) == "::1"_s, "IPv6 literal");
    site("[::1]", "[::1]");
    check(store.topPrivatelyControlledDomain("."_s).isEmpty() && store.topPrivatelyControlledDomain("..."_s).isEmpty(), "only dots");
    check(store.topPrivatelyControlledDomain("a.co.uk.."_s).isEmpty(), "repeated final dots");
    check(store.domainWithoutPublicSuffix("x.a.co.uk."_s) == "x.a"_s, "labels before suffix");
    check(store.publicSuffix(URL { "https://x.a.co.uk./"_s }) == "co.uk."_s, "URL suffix");
    return wrong;
}

static unsigned wrongVaryAnswers()
{
    HashMap<String, String> headers;
    uint64_t expected = 0;
    unsigned wrong = WebKit::sizeOfVaryHeaders(headers) != 0;
    for (unsigned i = 0; i < 256; ++i) {
        auto key = makeString("x-vary-"_s, i);
        auto value = makeString("answer-"_s, i);
        headers.add(key, value);
        expected += WebKit::costOfEntry + key.sizeInBytes() + value.sizeInBytes();
        wrong += WebKit::sizeOfVaryHeaders(headers) < expected;
    }
    return wrong;
}

static unsigned wrongPortAnswers()
{
    using namespace WebCore;
    unsigned wrong = 0;
    auto check = [&](bool ok, const char* name) {
        if (!ok) {
            printf("PLACE wrong port: %s\n", name);
            ++wrong;
        }
    };
    MessagePortChannelRegistry registry;
    ProcessIdentifier sender { 1 }, destination { 2 };
    MessagePortIdentifier a { sender, PortIdentifier { 1 } };
    MessagePortIdentifier b { sender, PortIdentifier { 2 } };
    MessagePortIdentifier unseen { sender, PortIdentifier { 3 } };
    std::array pair { TransferredMessagePort { a, b } };
    std::array unknown { TransferredMessagePort { unseen, b } };

    registry.didCreateMessagePortChannel(a, b);
    check(!registry.mayHandOver(pair, sender), "still held");
    registry.didDisentangleMessagePort(a);
    registry.recordPendingTransferOrigin(a, sender);
    check(registry.mayHandOver(pair, sender), "released");
    registry.recordPendingTransferDestination(a, destination);
    check(!registry.claimPendingTransferDestination(a, sender), "other recipient");
    check(registry.claimPendingTransferDestination(a, destination), "intended recipient");
    check(!registry.claimPendingTransferDestination(a, destination), "already claimed");
    registry.didEntangleLocalToRemote(a, b, destination);

    check(registry.mayHandOver(unknown, sender), "unknown port has no sender claim");
    registry.recordPendingTransferDestination(unseen, destination);
    check(!registry.claimPendingTransferDestination(unseen, destination), "unknown port has no destination");
    registry.didDisentangleMessagePort(b);
    registry.recordPendingTransferOrigin(b, sender);
    std::array twice { TransferredMessagePort { b, a }, TransferredMessagePort { b, a } };
    check(!registry.mayHandOver(twice, sender), "twice in one message");
    registry.recordPendingTransferDestination(b, destination);
    registry.didCloseMessagePort(a);
    registry.didCloseMessagePort(b);
    check(!registry.existingChannelContainingPort(b), "last endpoint closed");
    check(!registry.claimPendingTransferDestination(b, destination), "retired destination");
    registry.recordPendingTransferDestination(b, destination);
    check(!registry.claimPendingTransferDestination(b, destination), "closed channel");
    return wrong;
}

static unsigned wrongWebsiteAnswers()
{
    unsigned wrong = 0;
    auto check = [&](const char* protocol, const char* host, std::optional<uint16_t> port, bool expected) {
        WebCore::SecurityOriginData origin { String::fromUTF8(protocol), String::fromUTF8(host), port };
        if (WebKit::isWebsite(origin) != expected) {
            printf("PLACE wrong website: %s %s port %u\n", protocol, host, static_cast<unsigned>(port.value_or(0)));
            ++wrong;
        }
    };
    for (auto host : { "example.com", "sub.example.com", "localhost", "127.0.0.1", "[::1]", "xn--bcher-kva.example", "example.com." }) {
        check("http", host, std::nullopt, true);
        check("https", host, 8443, true);
    }
    check("http", "example.com", 80, false);
    check("https", "example.com", 443, false);
    check("file", "process 1", std::nullopt, false);
    check("ftp", "example.com", std::nullopt, false);
    for (auto host : { "", "Example.com", "a b", "a/b", "a?b", "a#b", "a@b", "a:42", "a%62" })
        check("https", host, std::nullopt, false);
    return wrong;
}

namespace NavigationIdentifierTests {

// Keep WebCore's URL parsing and comparison. Only the objects that would need a live page are stand-ins.
using Request = WebCore::ResourceRequest;

struct Navigation {
    Request request;
    bool fromBrowser { true };
    bool history { false };
    bool reload { false };
    bool alreadyAsked { false };
    bool supplied { false };
    bool substituteData() const { return supplied; }
    const Request& currentRequest() const { return request; }
    bool isFromAPIClientRequest() const { return fromBrowser; }
    bool targetItem() const { return history; }
    bool reloadItem() const { return reload; }
    bool lastNavigationAction() const { return alreadyAsked; }
};

struct Action {
    Request request;
    struct Response {
        bool present;
        bool isNull() const { return !present; }
    } redirectResponse;
    std::optional<Request> originalRequest { };
    String downloadAttribute { };
    std::optional<unsigned> ownerPermissionsPolicy { };
    String clientRedirectSourceForHistory { };
    std::optional<unsigned> privateClickMeasurement { };
};

template<class Rule> static unsigned wrongAnswers(bool isLoud)
{
    auto request = [](const char* text) { return Request { URL { String::fromUTF8(text) } }; };
    Navigation browser { request("http://localhost/one") };
    Navigation secure { request("https://localhost/one") };
    Navigation local { request("file:///one") };
    auto page = browser, history = browser, reload = browser, later = browser;
    page.fromBrowser = false;
    page.alreadyAsked = true;
    history.history = true;
    reload.reload = true;
    later.alreadyAsked = true;

    Action same { request("http://localhost/two"), { false } };
    Action upgrade { request("https://localhost/two"), { false } };
    Action other { request("https://127.0.0.1/two"), { false } };
    Action redirect { other.request, { true } };
    Action sameRedirect { same.request, { true } };

    unsigned wrong = 0;
    auto check = [&](const char* name, bool drop, const Navigation* navigation, Action action) {
        Rule::restore(navigation, action);
        if (Rule::drops(navigation, action) != drop) {
            if (isLoud)
                printf("PLACE wrong: %s should %s the navigation ID\n", name, drop ? "drop" : "keep");
            ++wrong;
        }
    };
    check("no navigation", false, nullptr, other);
    check("same domain", false, &browser, same);
    check("HTTP to HTTPS", false, &browser, upgrade);
    check("browser request", false, &browser, other);
    check("secure browser request", false, &secure, other);
    check("another question without a redirect", true, &later, other);
    check("early redirect", true, &browser, redirect);
    check("redirect after the first question", false, &later, redirect);
    check("early same-site redirect", true, &browser, sameRedirect);
    check("later same-site redirect", false, &later, sameRedirect);
    check("page request", false, &page, other);
    check("history item", false, &history, other);
    check("reload", false, &reload, other);
    check("local file", false, &local, other);
    Navigation sibling { request("https://a.example.com/") };
    Navigation suffix { request("https://github.io/") };
    Navigation tenant { request("https://a.github.io/") };
    sibling.alreadyAsked = suffix.alreadyAsked = tenant.alreadyAsked = true;
    check("sibling hosts", false, &sibling, { request("https://b.example.com/"), { false } });
    check("public suffix to tenant", true, &suffix, { tenant.request, { false } });
    check("tenant to public suffix", true, &tenant, { suffix.request, { false } });

    auto mainPage = [](Request value) {
        value.setIsTopSite(true);
        value.setFirstPartyForCookies(value.url());
        return value;
    };
    auto expect = [&](const char* name, const Navigation& navigation, Action action, const Request& wanted) {
        Rule::restore(&navigation, action);
        auto matches = [&](const Request& actual) {
            return actual.isTopSite() == wanted.isTopSite()
                && actual.firstPartyForCookies() == wanted.firstPartyForCookies()
                && actual.sameSiteDisposition() == wanted.sameSiteDisposition()
                && actual == wanted;
        };
        if (!matches(action.request) || (action.originalRequest && !matches(*action.originalRequest))) {
            if (isLoud)
                printf("PLACE wrong request: %s\n", name);
            ++wrong;
        }
    };
    expect("page", page, same, same.request);
    expect("history", history, same, same.request);
    expect("reload", reload, same, same.request);
    expect("local file", local, same, same.request);
    expect("later action", later, same, same.request);
    expect("redirect", browser, redirect, redirect.request);
    auto supplied = browser;
    supplied.supplied = true;
    expect("substitute content", supplied, same, same.request);
    expect("browser path", browser, same, mainPage(browser.request));
    expect("browser address", browser, other, mainPage(browser.request));
    expect("HTTPS", browser, upgrade, mainPage(secure.request));
    expect("HTTPS stays", secure, same, mainPage(secure.request));
    expect("nonstandard port", browser, { request("https://localhost:8443/one"), { false } }, mainPage(browser.request));
    Navigation port { request("http://localhost:8080/a#part") };
    expect("same port", port, { request("https://localhost:8080/a#part"), { false } }, mainPage(request("https://localhost:8080/a#part")));
    Navigation canonical { request("http://reader@EXAMPLE.com:80#part") };
    expect("parsed URL", canonical, { request("http://reader@example.com/#part"), { false } }, mainPage(canonical.request));
    expect("upgrade with fragment", canonical, { request("https://example.com:443/"), { false } }, mainPage(request("https://reader@example.com/#part")));
    for (auto* address : { "about:blank", "data:,hello" }) {
        Navigation direct { request(address) };
        expect(address, direct, same, direct.request);
        check("before a direct load", true, &direct, redirect);
    }

    auto post = browser;
    post.request.setHTTPMethod("POST"_s);
    post.request.setHTTPContentType("text/plain"_s);
    post.request.setHTTPBody(WebCore::FormData::create(Vector<uint8_t> { 1, 2, 3 }));
    expect("request with body", post, { browser.request, { false }, same.request }, mainPage(post.request));
    auto topPost = mainPage(post.request);
    auto anotherBody = topPost;
    anotherBody.setHTTPBody(WebCore::FormData::create(Vector<uint8_t> { 4, 5 }));
    expect("body alone", post, { anotherBody, { false } }, topPost);
    auto anotherType = topPost;
    anotherType.setHTTPContentType("application/octet-stream"_s);
    expect("header alone", post, { anotherType, { false } }, topPost);
    Action equal { topPost, { false }, topPost };
    Rule::restore(&post, equal);
    if (!equal.originalRequest || equal.request != topPost || *equal.originalRequest != topPost) {
        if (isLoud)
            printf("PLACE wrong request: equal request changed\n");
        ++wrong;
    }
    expect("original alone", post, { topPost, { false }, anotherType }, topPost);
    auto securePost = post.request;
    securePost.setURL(URL { secure.request.url() });
    expect("upgrade with body", post, upgrade, mainPage(securePost));

    auto top = mainPage(browser.request);
    expect("direct address", browser, { browser.request, { false } }, top);
    using Disposition = Request::SameSiteDisposition;
    constexpr std::array dispositions { Disposition::Unspecified, Disposition::SameSite, Disposition::CrossSite };
    for (auto given : dispositions) {
        auto source = browser;
        source.request.setSameSiteDisposition(given);
        auto wanted = mainPage(source.request);
        for (auto reported : dispositions) {
            if (reported == given)
                continue;
            auto current = top;
            current.setSameSiteDisposition(reported);
            expect("browser disposition", source, { current, { false } }, wanted);
            expect("original disposition", source, { wanted, { false }, current }, wanted);
        }
    }

    auto details = [&](const char* name, const Navigation* navigation, Action action, bool cleared, const Request* replacement = nullptr) {
        auto expected = replacement ? *replacement : action.request;
        auto original = action.originalRequest;
        action.downloadAttribute = "report"_s;
        action.ownerPermissionsPolicy = 1;
        action.clientRedirectSourceForHistory = "https://example.com/start"_s;
        action.privateClickMeasurement = 2;
        Rule::restore(navigation, action);
        bool ok = cleared
            ? action.downloadAttribute.isNull() && !action.ownerPermissionsPolicy && action.clientRedirectSourceForHistory.isNull() && !action.privateClickMeasurement
            : action.downloadAttribute == "report"_s && action.ownerPermissionsPolicy == 1 && action.clientRedirectSourceForHistory == "https://example.com/start"_s && action.privateClickMeasurement == 2;
        if (!ok || action.request != expected || action.originalRequest != original) {
            if (isLoud)
                printf("PLACE wrong action details: %s\n", name);
            ++wrong;
        }
    };
    details("first", &browser, same, true, &top);
    details("equal", &browser, { top, { false }, top }, true);
    details("page", nullptr, same, false);
    details("page window", &page, same, false);
    details("later equal", &later, { top, { false } }, false);
    details("later fragment", &later, { request("http://localhost/one#part"), { false } }, false);
    details("redirect", &browser, redirect, false);
    history.fromBrowser = false;
    reload.fromBrowser = false;
    supplied.fromBrowser = false;
    details("history", &history, same, true);
    details("reload", &reload, same, true);
    details("substitute content", &supplied, same, true);
    details("file", &local, same, true);
    return wrong;
}

} // namespace NavigationIdentifierTests

#ifdef EACH_LINK
namespace NewTabTests {

using Request = WebCore::ResourceRequest;
using Site = Request::SameSiteDisposition;

template<auto copyOf> static unsigned wrongAnswers(bool isLoud)
{
    unsigned wrong = 0;
    auto url = [](const char* text) { return URL { String::fromUTF8(text) }; };
    auto check = [&](const char* page, const Request& link, std::optional<Site> wanted) {
        auto copy = copyOf(url(page), link);
        auto expected = link;
        if (wanted)
            expected.setSameSiteDisposition(*wanted);
        if (copy.has_value() == wanted.has_value() && (!copy || (*copy == expected && copy->sameSiteDisposition() == *wanted)))
            return;
        ++wrong;
        if (isLoud)
            printf("PLACE wrong link: from %s to %s (%d)\n", page, link.url().string().utf8().data(), static_cast<int>(link.sameSiteDisposition()));
    };
    constexpr std::array said { Site::Unspecified, Site::SameSite, Site::CrossSite };
    constexpr auto page = "https://a.example.com/start", blob = "blob:https://a.example.com/6e1f9f7e";
    for (auto disposition : said) {
        auto link = [&](const char* address) {
            Request request { url(address) };
            request.setSameSiteDisposition(disposition);
            return request;
        };
        // Within a site the link keeps what it said of itself: a frame of another site may have it.
        for (auto* address : { "https://a.example.com/start", "https://b.example.com/", "https://example.com:8443/x#y", "http://a.example.com/" })
            check(page, link(address), disposition);
        check("http://localhost:8000/", link("http://localhost:9000/"), disposition);
        for (auto* address : { "https://example.org/", "https://example.com.evil.example/", "https://notexample.com/", "http://127.0.0.1/", "file:///home/u/a.html" })
            check(page, link(address), Site::CrossSite);
        check("https://a.github.io/", link("https://b.github.io/"), Site::CrossSite);
        // A page that belongs to no website has none in common with where its link goes.
        for (auto* from : { "about:blank", "data:text/html,x", "file:///home/u/a.html", blob, "" })
            check(from, link("https://a.example.com/"), Site::CrossSite);
        check("file:///home/u/a.html", link("file:///home/u/b.html"), Site::CrossSite);
        for (auto* address : { "about:blank", "data:text/html,x", "javascript:void(0)", blob, "mailto:a@example.com", "https://", "" })
            check(page, link(address), std::nullopt);
        auto form = link("https://a.example.com/pay");
        form.setHTTPMethod("POST"_s);
        check(page, form, std::nullopt);
        form.setHTTPBody(WebCore::FormData::create(Vector<uint8_t> { 1, 2, 3 }));
        check(page, form, std::nullopt);
        form.setHTTPMethod("GET"_s);
        check(page, form, std::nullopt);
        auto head = link("https://a.example.com/");
        head.setHTTPMethod("HEAD"_s);
        check(page, head, std::nullopt);
    }
    return wrong;
}

} // namespace NewTabTests
#endif

template<class Place> static unsigned wrongAnswers(bool isLoud)
{
    unsigned wrong = 0;
    auto is = [&](bool wanted, bool answer, const char* what) {
        if (wanted == answer)
            return;
        ++wrong;
        if (isLoud)
            printf("PLACE wrong: %s is %s\n", what, answer ? "true" : "false");
    };
#define IS(wanted, ...) is(wanted, __VA_ARGS__, #__VA_ARGS__)
    auto url = [](const char* text) { return URL { String::fromUTF8(text) }; };
    constexpr auto page = "file:///home/u/doc/a.html", site = "https://site.example/a.html", siteBlob = "blob:https://site.example/6e1f9f7e", ownBlob = "blob:file:///6e1f9f7e",
        nobodysBlob = "blob:null/6e1f9f7e";

    {
        Place fresh;
        IS(true, fresh.mayShow(url(page), true));
        IS(false, fresh.mayShow(url(page), false));
        IS(true, fresh.mayShow(url(site), true));
        IS(true, fresh.mayShow(url(site), false));
        IS(true, fresh.mayShow(url("about:blank"), false));
        IS(true, fresh.mayShow(url(siteBlob), false));
        IS(true, fresh.mayShow(url(ownBlob), true));
        IS(false, fresh.isGiven());
        IS(false, fresh.mayHaveShown(url(page)));
        IS(true, fresh.mayHaveShown(url(site)));
        IS(false, fresh.mayHaveShown(url(ownBlob)));
        // Whose Blob it is that comes first, nobody knows.
        fresh.willShow(url(ownBlob), { });
        IS(false, fresh.mayShow(url(page), true));
        fresh.willShow(url(page), { });
        IS(false, fresh.isGiven());
        IS(true, Place::plainPath(url("file:///home/u/a%00b")).isNull());
        IS(false, fresh.holds(url(page)));
        IS(false, fresh.holds(String { }));
    }
    {
        Place local;
        local.willShow(url(page), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        IS(true, local.holds(url(page)));
        IS(true, local.holds(url("file:///home/u/doc/sub/b.js?x#y")));
        IS(false, local.holds(url("file:///home/u/doc")));
        IS(false, local.holds(url("file:///home/u/docs/b.js")));
        IS(false, local.holds(url("file:///home/u/secret")));
        IS(false, local.holds(url("file:///home/u/doc/../secret")));
        IS(false, local.holds(url("file:///home/u/doc/..%2Fsecret")));
        IS(false, local.holds(url("file:///home/u/doc/%2e%2e%2f%2e%2e%2fsecret")));
        IS(true, local.holds(url("file:///home/u/doc/x%2F..%2Fb.js")));
        IS(false, local.holds(url("https://site.example/home/u/doc/b.js")));
        IS(true, local.mayShow(url("file:///home/u/doc/b.html"), false));
        IS(false, local.mayShow(url("file:///home/u/b.html"), false));
        IS(false, local.mayShow(url("file:///home/u/b.html"), true));
        IS(true, local.mayShow(url("about:blank"), false));
        // The address says what the process wrote that made the Blob. Whose it is, the caller knows.
        IS(false, local.mayShow(url(ownBlob), false));
        IS(false, local.mayShow(url(nobodysBlob), false));
        IS(true, local.mayShow(url(ownBlob), false, true));
        IS(true, local.mayShow(url(nobodysBlob), false, true));
        IS(false, local.mayShow(url(siteBlob), false));
        IS(false, local.mayShow(url(siteBlob), false, true));
        IS(false, local.mayShow(url(site), false));
        IS(false, local.mayShow(url(site), true));
        IS(false, local.mayShow(url("data:text/html,x"), false));
        IS(true, local.isGiven());
        IS(true, local.mayHaveShown(url(page)));
        IS(true, local.mayHaveShown(url("file:///home/u/doc/sub/b.html?x#y")));
        IS(false, local.mayHaveShown(url("file:///home/u/b.html")));
        IS(true, local.mayHaveShown(url("about:blank")));
        IS(true, local.mayHaveShown(url(ownBlob)));
        IS(false, local.mayHaveShown(url(site)));
        IS(false, local.mayHaveShown(url(siteBlob)));
        // The first page's place stays.
        local.willShow(url("file:///home/u/doc/sub/c.html"), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        local.willShow(url("file:///etc/c.html"), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        local.willShow(url("about:blank"), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        local.willShow(url(ownBlob), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        // Whatever led to a website here: it stays a process that may read files, and each website is refused to it.
        local.willShow(url(site), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        IS(false, local.hasWebsite());
        IS(false, local.mayShow(url(site), true));
        local.willRunWebsite();
        IS(true, local.isGiven());
        IS(false, local.hasWebsite());
    }
    {
        Place worker;
        worker.willRunWebsite();
        IS(false, worker.mayShow(url(page), true));
        IS(true, worker.mayShow(url(site), false));
    }
    auto place = [&](const char* page, const char* directory) {
        Place given;
        given.willShow(url(page), url(directory));
        return given;
    };
    IS(true, place("file:///home/u/doc/sub/a.html", "file:///home/u/doc/").path() == "/home/u/doc/"_s);
    IS(true, place("file:///home/u/doc/sub/a.html", "file:///home/u/doc").path() == "/home/u/doc/"_s);
    IS(true, place("file:///home/u/doc/sub/a.html", "file:///home/u/do").path() == "/home/u/doc/sub/"_s);
    IS(true, place("file:///home/u/doc/a.html", "file:///etc/").path() == "/home/u/doc/"_s);
    IS(true, place("file:///home/u/doc/a.html", "file:///").path() == "/home/u/doc/"_s);
    IS(true, place("file:///home/u/doc/a.html", "https://site.example/home/").path() == "/home/u/doc/"_s);
    IS(true, place("file:///home/u%2Fdoc/a.html", "").path() == "/home/u/doc/"_s);
    auto root = place("file:///a.html", "file:///");
    IS(true, root.holds(url("file:///a.html")));
    IS(false, root.holds(url("file:///b.html")));
    IS(false, root.holds(url("file:///a.html.bak")));
    IS(false, root.holds(url("file:///etc/passwd")));
#undef IS
    return wrong;
}

// How much a website keeps in memory. A slow count is remembered for ten times as long as it took, for a second at most.
template<class Manager> static unsigned wrongQuotaAnswers(bool isLoud)
{
    unsigned wrong = 0;
    auto check = [&](bool ok, const char* what) {
        if (ok)
            return;
        ++wrong;
        if (isLoud)
            printf("PLACE wrong quota: %s\n", what);
    };
    struct Site {
        uint64_t used;
        Seconds takes;
        unsigned counts { 0 };
    };
    static constexpr uint64_t quota = 1024 * 1024;
    auto keep = [](Site& site, uint64_t most) {
        return Manager::create({ most, 0, { }, { }, true }, [&site] {
            ++site.counts;
            if (site.takes)
                WTF::sleep(site.takes);
            return site.used;
        });
    };
    {
        Site site { quota - 10 * (costOfEntry + 1), 60_ms };
        auto manager = keep(site, quota);
        check(!manager->mayKeepInMemory(quota), "more than there is room for");
        unsigned taken = 0;
        for (unsigned i = 0; i < 12; ++i)
            taken += manager->mayKeepInMemory(1);
        check(taken == 10, "ten small ones fit, each with its cost");
        check(site.counts == 1, "one count serves them all");
        site.used = 0;
        manager->memoryDecreased();
        check(manager->mayKeepInMemory(1) && site.counts == 2, "a count when something has gone");
    }
    {
        Site site { quota / 2, 40_ms };
        auto manager = keep(site, quota);
        manager->mayKeepInMemory(quota);
        for (auto end = MonotonicTime::now() + 2500_ms; site.counts < 2 && MonotonicTime::now() < end; WTF::sleep(5_ms))
            manager->mayKeepInMemory(1);
        check(site.counts == 2, "a new count although somebody asks all the time");
    }
    {
        Site site { quota / 2, 300_ms };
        auto manager = keep(site, quota);
        manager->mayKeepInMemory(quota);
        check(manager->hasRecentCount(), "a slow count is remembered");
        WTF::sleep(1200_ms);
        check(!manager->hasRecentCount(), "for a second at most");
    }
    {
        Site site { quota - 1000, 60_ms };
        auto manager = keep(site, quota);
        check(manager->availableIndexSpace() == 1000 - costOfEntry, "room for a list");
        check(!manager->mayKeepInMemory(1000), "a list that is too long with its cost");
        check(manager->mayKeepInMemory(1000 - costOfEntry), "a list that fits");
        check(!manager->mayKeepInMemory(1) && site.counts == 1, "nothing beside it");
    }
    {
        Site site { 0, 0_s };
        auto manager = keep(site, 100 * quota);
        for (unsigned i = 0; i < 200; ++i)
            manager->mayKeepInMemory(1);
        check(site.counts >= 3, "a count after some grants");
    }
    {
        unsigned denied = 0, others = 0;
        {
            Ref<Manager> manager = Manager::create({ quota, 0, [](auto, uint64_t, uint64_t, uint64_t) { }, { }, false }, [] { return quota; });
            for (unsigned i = 0; i < 3; ++i) {
                manager->requestSpace(2 * quota, [&](typename Manager::Decision decision) {
                    ++(decision == Manager::Decision::Deny ? denied : others);
                });
            }
            check(!denied && !others, "three wait for the user's word");
        }
        check(denied == 3 && !others, "each of them has an answer when the site goes");
    }
    return wrong;
}

int main()
{
    WTF::initializeMainThread();
    unsigned wrong = wrongSiteAnswers();
    printf("PLACE %s sites: %u wrong answers\n", wrong ? "RED" : "ok", wrong);
    wrong = wrongVaryAnswers();
    printf("PLACE %s vary: %u wrong answers\n", wrong ? "RED" : "ok", wrong);
    wrong = wrongPortAnswers();
    printf("PLACE %s ports: %u wrong answers\n", wrong ? "RED" : "ok", wrong);
    wrong = wrongWebsiteAnswers();
    printf("PLACE %s websites: %u wrong answers\n", wrong ? "RED" : "ok", wrong);
    wrong = NavigationIdentifierTests::wrongAnswers<Rule0>(true);
    printf("PLACE %s navigation 0 the rule: %u wrong answers\n", wrong ? "RED" : "ok", wrong);
#define POLICY_FAULT(n, what) wrong = NavigationIdentifierTests::wrongAnswers<Rule##n>(false); printf("PLACE %s navigation %d %s: %u wrong answers\n", wrong ? "ok" : "RED", n, what, wrong);
    EACH_POLICY(POLICY_FAULT)
#ifdef EACH_LINK
    wrong = NewTabTests::wrongAnswers<Link0::requestForNewTab>(true);
    printf("PLACE %s link 0 the rule: %u wrong answers\n", wrong ? "RED" : "ok", wrong);
#define LINK_FAULT(n, what) wrong = NewTabTests::wrongAnswers<Link##n::requestForNewTab>(false); printf("PLACE %s link %d %s: %u wrong answers\n", wrong ? "ok" : "RED", n, what, wrong);
    EACH_LINK(LINK_FAULT)
#endif
    wrong = wrongAnswers<Place0::LocalPlace>(true);
    printf("PLACE %s 0 the rule: %u wrong answers\n", wrong ? "RED" : "ok", wrong);
#define FAULT(n, what) wrong = wrongAnswers<Place##n::LocalPlace>(false); printf("PLACE %s %d %s: %u wrong answers\n", wrong ? "ok" : "RED", n, what, wrong);
    EACH(FAULT)
    wrong = wrongQuotaAnswers<Quota0::OriginQuotaManager>(true);
    printf("PLACE %s quota 0 the rule: %u wrong answers\n", wrong ? "RED" : "ok", wrong);
#define QUOTA_FAULT(n, what) wrong = wrongQuotaAnswers<Quota##n::OriginQuotaManager>(false); printf("PLACE %s quota %d %s: %u wrong answers\n", wrong ? "ok" : "RED", n, what, wrong);
    EACH_QUOTA(QUOTA_FAULT)
    return 0;
}
#endif
