// These questions also compile alone with -std=c++20 -fsyntax-only and Shared/thylacine on the include path.
#include "WorkerOwnership.h"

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

} // namespace WorkerOwnershipTests

#ifdef EACH
// Put behind the rule and its faulty copies by placetest.sh.
#include "NavigationIdentifierPolicy.h"
#include <cstdio>
#include <wtf/MainThread.h>

namespace NavigationIdentifierTests {

// Keep WebCore's URL parsing and comparison. Only the objects that would need a live page are stand-ins.
struct Request {
    URL address;
    const URL& url() const { return address; }
};

struct Navigation {
    Request request;
    bool fromBrowser { true };
    bool history { false };
    bool reload { false };
    bool alreadyAsked { false };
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
};

static unsigned wrongAnswers()
{
    auto request = [](const char* text) { return Request { URL { String::fromUTF8(text) } }; };
    Navigation browser { request("http://localhost/one") };
    Navigation secure { request("https://localhost/one") };
    Navigation local { request("file:///one") };
    auto page = browser, history = browser, reload = browser, later = browser;
    page.fromBrowser = false;
    history.history = true;
    reload.reload = true;
    later.alreadyAsked = true;

    Action same { request("http://localhost/two"), { false } };
    Action upgrade { request("https://localhost/two"), { false } };
    Action other { request("https://127.0.0.1/two"), { false } };
    Action redirect { other.request, { true } };
    Action sameRedirect { same.request, { true } };

    unsigned wrong = 0;
    auto check = [&](const char* name, bool drop, const Navigation* navigation, const Action& action) {
        if (WebKit::shouldDropNavigationID(navigation, action) != drop) {
            printf("PLACE wrong: %s should %s the navigation ID\n", name, drop ? "drop" : "keep");
            ++wrong;
        }
    };
    check("no navigation", false, nullptr, other);
    check("same domain", false, &browser, same);
    check("HTTP to HTTPS", false, &browser, upgrade);
    check("different domain", true, &browser, other);
    check("different domain from HTTPS", true, &secure, other);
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
    check("sibling hosts", false, &sibling, { request("https://b.example.com/"), { false } });
    check("public suffix to tenant", true, &suffix, { tenant.request, { false } });
    check("tenant to public suffix", true, &tenant, { suffix.request, { false } });
    return wrong;
}

} // namespace NavigationIdentifierTests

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

int main()
{
    WTF::initializeMainThread();
    unsigned wrong = NavigationIdentifierTests::wrongAnswers();
    printf("PLACE %s navigation: %u wrong answers\n", wrong ? "RED" : "ok", wrong);
    wrong = wrongAnswers<Place0::LocalPlace>(true);
    printf("PLACE %s 0 the rule: %u wrong answers\n", wrong ? "RED" : "ok", wrong);
#define FAULT(n, what) wrong = wrongAnswers<Place##n::LocalPlace>(false); printf("PLACE %s %d %s: %u wrong answers\n", wrong ? "ok" : "RED", n, what, wrong);
    EACH(FAULT)
    return 0;
}
#endif
