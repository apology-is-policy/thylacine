// storetest: the engine's own store of cookies and list of https hosts, asked directly, for what no page of a test server can reach.
// One line "STORE ok|RED what" per check; ends with the number of reds. Built by storetest.sh beside the engine, no part of it.
#include "config.h"
#include "HSTSPoliciesCurl.h"

#include <WebCore/Cookie.h>
#include <WebCore/CookieJar.h>
#include <WebCore/NetworkStorageSession.h>
#include <WebCore/SameSiteInfo.h>
#include <WebCore/ShouldRelaxThirdPartyCookieBlocking.h>
#include <algorithm>
#include <cstdio>
#include <pal/SessionID.h>
#include <string>
#include <unistd.h>
#include <wtf/MainThread.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringConcatenateNumbers.h>

using namespace WebCore;

static int red;

static void say(bool good, const char* what, const std::string& got = { })
{
    printf("STORE %s %s%s%s\n", good ? "ok" : "RED", what, got.empty() ? "" : ": ", got.c_str());
    red += !good;
}

static std::string text(const String& string)
{
    auto utf8 = string.utf8();
    std::string result;
    for (char c : byteCast<char>(utf8.span()))
        result += c == '\r' ? '~' : c == '\n' ? '|' : c;
    return result;
}

static std::string sorted(const String& cookies)
{
    Vector<String> parts;
    for (auto& part : cookies.split(';'))
        parts.append(part.trim([](char16_t c) { return c == ' '; }));
    std::ranges::sort(parts, WTF::codePointCompareLessThan);
    std::string result;
    for (auto& part : parts)
        result += (result.empty() ? "" : "; ") + text(part);
    return result;
}

static const SameSiteInfo own { true, true, true };

struct Store {
    std::unique_ptr<NetworkStorageSession> session { makeUnique<NetworkStorageSession>(PAL::SessionID::generateEphemeralSessionID()) };

    void answer(ASCIILiteral at, const String& header)
    {
        URL url { String { at } };
        session->setCookiesFromHTTPResponse(url, own, url, header);
    }
    void script(ASCIILiteral at, const String& cookie)
    {
        URL url { String { at } };
        session->setCookiesFromDOM(url, own, url, std::nullopt, std::nullopt, ApplyTrackingPrevention::Yes, RequiresScriptTrackingPrivacy::No, cookie, ShouldRelaxThirdPartyCookieBlocking::No, IsKnownCrossSiteTracker::No);
    }
    std::string sent(ASCIILiteral at)
    {
        URL url { String { at } };
        return sorted(session->cookieRequestHeaderFieldValue(url, own, url, std::nullopt, std::nullopt, IncludeSecureCookies::Yes, ApplyTrackingPrevention::Yes, ShouldRelaxThirdPartyCookieBlocking::No, IsKnownCrossSiteTracker::No).first);
    }
    std::string read(ASCIILiteral at)
    {
        URL url { String { at } };
        return sorted(session->cookiesForDOM(url, own, url, std::nullopt, std::nullopt, IncludeSecureCookies::Yes, ApplyTrackingPrevention::Yes, ShouldRelaxThirdPartyCookieBlocking::No, IsKnownCrossSiteTracker::No).first);
    }
};

static Cookie cookie(const String& name, const String& value, const String& domain)
{
    Cookie result;
    result.name = name;
    result.value = value;
    result.domain = domain;
    result.path = "/"_s;
    result.session = true;
    result.sameSite = Cookie::SameSitePolicy::None;
    return result;
}

static void suffixes()
{
    Store store;
    store.answer("https://github.io/"_s, "own=1; Path=/"_s);
    store.answer("https://github.io/"_s, "asked=1; Domain=github.io; Path=/"_s);
    store.answer("https://github.io/"_s, "dotted=1; Domain=.github.io; Path=/"_s);
    auto at = store.sent("https://github.io/"_s);
    say(at == "asked=1; dotted=1; own=1", "a host that is a public suffix keeps its own cookies", at);
    store.answer("https://a.github.io/"_s, "stolen=1; Domain=github.io; Path=/"_s);
    store.answer("https://a.github.io/"_s, "mine=1; Path=/"_s);
    at = store.sent("https://a.github.io/"_s);
    say(at == "mine=1", "below it are other sites, which neither set nor see them", at);
    say(store.sent("https://github.io/"_s) == "asked=1; dotted=1; own=1", "and theirs are not its own");
    store.answer("https://www.site.example/"_s, "wide=1; Domain=site.example; Path=/"_s);
    say(store.sent("https://other.site.example/"_s) == "wide=1", "a Domain that is no suffix is as before");
}

static void rawCookies()
{
    URL victim { "https://victim.example/"_s }, evil { "https://evil.example/"_s }, open { "http://victim.example/"_s };
    auto tries = [&](const char* what, bool wanted, Cookie&& raw, const URL& url, const URL& firstParty) {
        Store store;
        store.session->setCookie(raw, url, firstParty);
        auto sent = store.sent("https://victim.example/"_s);
        say(sent.empty() == !wanted, what, sent);
    };
    tries("a page's process sets a cookie of its own site", true, cookie("a"_s, "1"_s, "victim.example"_s), victim, victim);
    tries("one for the hosts below as well", true, cookie("a"_s, "1"_s, ".victim.example"_s), victim, victim);
    tries("none with a line in its value", false, cookie("a"_s, "1\r\nX-Planted: yes"_s, ".victim.example"_s), victim, victim);
    tries("none with a line in its name", false, cookie("a\r\nX-Planted: yes"_s, "1"_s, ".victim.example"_s), victim, victim);
    auto lax = cookie("a"_s, "1"_s, ".victim.example"_s);
    lax.sameSite = Cookie::SameSitePolicy::Lax;
    tries("none for another site that is not for all sites", false, WTF::move(lax), victim, evil);
    tries("none for a host that is not the one it names", false, cookie("a"_s, "1"_s, "victim.example"_s), evil, evil);
    auto hidden = cookie("a"_s, "1"_s, "victim.example"_s);
    hidden.httpOnly = true;
    tries("none that scripts may not see", false, WTF::move(hidden), victim, victim);
    auto secure = cookie("a"_s, "1"_s, "victim.example"_s);
    secure.secure = true;
    tries("none for https alone over http", false, Cookie { secure }, open, open);
    tries("but over https", true, WTF::move(secure), victim, victim);
    tries("none that breaks the promise of its prefix", false, cookie("__Host-a"_s, "1"_s, ".victim.example"_s), victim, victim);

    Store store;
    store.session->setCookie(cookie("a"_s, "1\nX-Planted: yes"_s, "victim.example"_s));
    store.session->setCookies({ cookie("b"_s, "1\r\nX-Planted: yes"_s, "victim.example"_s), cookie("c"_s, "1"_s, "victim.example"_s) }, victim, victim);
    auto sent = store.sent("https://victim.example/"_s);
    say(sent == "c=1", "the browser's own way in takes no line either", sent);
}

static void names()
{
    Store store;
    store.script("http://shop.example/cart/"_s, "domain=eu; path=/"_s);
    store.script("http://shop.example/cart/"_s, "path=/away; path=/"_s);
    store.script("http://shop.example/cart/"_s, "secure=1"_s);
    store.script("http://shop.example/cart/"_s, "max-age=0"_s);
    store.script("http://shop.example/cart/"_s, "httponly"_s);
    auto read = store.read("http://shop.example/cart/"_s);
    for (auto* part : { "domain=eu", "path=/away", "secure=1", "max-age=0", "httponly" })
        say(read.find(part) != std::string::npos, "a cookie may be named like an attribute", part);
    store.answer("http://shop.example/"_s, "short=1; Max-Age=0; Path=/"_s);
    store.answer("http://shop.example/"_s, "; Path=/"_s);
    say(store.sent("http://shop.example/"_s).find("short") == std::string::npos, "an attribute behind it still counts");
}

static void bytes()
{
    Store store;
    store.answer("http://word.example/"_s, String::fromLatin1("legacy=\xfc; Path=/"));
    store.script("http://word.example/"_s, String::fromUTF8("name=k\xc5\xaf\xc5\x88; Path=/"));
    auto read = store.read("http://word.example/"_s);
    say(read == "legacy=\xc3\xbc; name=k\xc5\xaf\xc5\x88", "one cookie that is no UTF-8 leaves the others as they are", read);
    auto all = store.session->getAllCookies();
    say(all.size() == 2 && std::ranges::any_of(all, [](auto& cookie) { return cookie.value == String::fromUTF8("k\xc5\xaf\xc5\x88"); }), "the browser reads the same text");
    auto header = store.session->cookieRequestHeaderFieldValue(URL { "http://word.example/"_s }, own, URL { "http://word.example/"_s }, std::nullopt, std::nullopt, IncludeSecureCookies::No, ApplyTrackingPrevention::Yes, ShouldRelaxThirdPartyCookieBlocking::No, IsKnownCrossSiteTracker::No).first;
    auto sent = header.latin1();
    std::string raw { sent.data(), sent.length() };
    std::string shown;
    for (unsigned char c : raw)
        shown += c < 0x7f ? std::string(1, static_cast<char>(c)) : "%" + std::string(1, "0123456789abcdef"[c >> 4]) + "0123456789abcdef"[c & 15];
    say(shown == "legacy=%fc; name=k%c5%af%c5%88" || shown == "name=k%c5%af%c5%88; legacy=%fc", "and the server gets each one's bytes", shown);
    store.session->setCookie(cookie(String::fromUTF8("\xc5\xbe"), String::fromUTF8("\xc5\xaf"), "word.example"_s));
    store.answer("http://word.example/"_s, String::fromLatin1("\xfc=1; Path=/"));
    say(store.read("http://word.example/"_s).find("\xc5\xbe=\xc5\xaf") != std::string::npos, "a cookie of the browser's is bytes in the store too");
    store.session->deleteCookie(cookie(String::fromUTF8("\xc5\xbe"), { }, "word.example"_s), [] { });
    store.session->deleteCookie(cookie(String::fromUTF8("\xc3\xbc"), { }, "word.example"_s), [] { });
    read = store.read("http://word.example/"_s);
    say(read == "legacy=\xc3\xbc; name=k\xc5\xaf\xc5\x88", "and goes by the name that was read", read);
}

static void hosts()
{
    constexpr auto year = "max-age=31536000; includeSubDomains"_s, ten = "max-age=315360000"_s;
    auto below = [](const HashSet<String>& hosts, const String& name) {
        size_t count = 0;
        for (auto& host : hosts)
            count += host.endsWith(makeString('.', name));
        return count;
    };
    {
        WebKit::HSTSPolicies policies { String { } };
        policies.didReceiveHeader("bank.example"_s, year);
        policies.didReceiveHeader("www.bank.example"_s, year);
        for (int i = 0; i < 100; ++i)
            policies.didReceiveHeader(makeString('h', i, ".user.bank.example"_s), ten);
        auto known = policies.hosts();
        say(known.contains("bank.example"_s) && known.contains("www.bank.example"_s), "a part of a site does not push out the rest of it");
        say(below(known, "user.bank.example"_s) == 32, "it has room for 32", std::to_string(below(known, "user.bank.example"_s)));
        for (int i = 0; i < 100; ++i)
            policies.didReceiveHeader(makeString("h."_s, i, ".b.c.user.bank.example"_s), ten);
        known = policies.hosts();
        say(known.size() <= 64 && known.contains("bank.example"_s) && known.contains("www.bank.example"_s), "nor from further below", std::to_string(known.size()));
        for (int i = 0; i < 100; ++i)
            policies.didReceiveHeader(makeString('n', i, ".bank.example"_s), ten);
        known = policies.hosts();
        say(known.contains("bank.example"_s) && known.size() == 64, "the name above all of them stays", std::to_string(known.size()));
    }
    {
        WebKit::HSTSPolicies policies { String { } };
        for (int i = 0; i < 70; ++i)
            policies.didReceiveHeader(makeString('u', i, ".github.io"_s), year);
        policies.didReceiveHeader("github.io"_s, ten);
        say(policies.hosts().size() == 71, "a public suffix has no hosts of others to give up", std::to_string(policies.hosts().size()));
        policies.didReceiveHeader("u7.github.io"_s, "max-age=0"_s);
        say(policies.hosts().size() == 70 && policies.upgradedURL(URL { "http://u7.github.io/"_s }).isNull() && !policies.upgradedURL(URL { "http://u8.github.io/"_s }).isNull(), "who takes the promise back is forgotten");
    }
}

int main()
{
    WTF::initializeMainThread();
    suffixes();
    rawCookies();
    names();
    bytes();
    hosts();
    printf("STORE END %d red\n", red);
    fflush(stdout);
    _exit(red > 0);
}
