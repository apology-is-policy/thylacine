#include "config.h"
#include "Address.h"

#include <WebCore/PublicSuffixStore.h>
#include <stdlib.h>
#include <wtf/URLHelpers.h>
#include <wtf/text/CString.h>
#include <wtf/text/MakeString.h>

namespace Boosty {

static bool isSpace(char16_t character)
{
    return isUnicodeCompatibleASCIIWhitespace(character);
}

// "localhost:8080/x" and "example.org:81" begin like an address with a scheme and have none.
static bool hasScheme(StringView text)
{
    auto colon = text.find(':');
    if (colon == notFound || !colon || !isASCIIAlpha(text[0]))
        return false;
    for (auto character : text.left(colon).codeUnits()) {
        if (!isASCIIAlphanumeric(character) && character != '+' && character != '-')
            return false;
    }
    return colon + 1 == text.length() || !isASCIIDigit(text[colon + 1]);
}

static bool isLocal(const URL& url)
{
    auto host = url.host();
    return host == "localhost"_s || host.endsWith(".localhost"_s) || URL::hostIsIPAddress(host);
}

Destination destinationFor(const String& typed)
{
    auto text = typed.trim(isSpace);
    if (text.isEmpty())
        return { };

    if (text.startsWith('/'))
        return { URL::fileURLWithFileSystemPath(text), { } };
    if (text == "~"_s || text.startsWith("~/"_s)) {
        auto* home = getenv("HOME");
        if (!home || *home != '/')
            return { { }, "There is no home directory here."_s };
        return { URL::fileURLWithFileSystemPath(makeString(String::fromUTF8(home), StringView { text }.substring(1))), { } };
    }

    if (hasScheme(text)) {
        URL url { text };
        if (url.isValid() && (url.protocolIsInHTTPFamily() || url.protocolIsFile() || url.isAboutBlank()))
            return { WTF::move(url), { } };
        if (url.isValid() && !url.protocolIsInHTTPFamily())
            return { { }, makeString("Boosty does not open \""_s, url.protocol(), ":\" addresses."_s) };
        return { { }, "This address is not written correctly."_s };
    }

    // One word is an address when something in it says so. Nothing that a user writes here is sent to anybody else to find out.
    auto end = text.find([](char16_t character) {
        return character == '/' || character == '?' || character == '#';
    });
    auto host = StringView { text }.left(end == notFound ? text.length() : end);
    bool looksLikeHost = host == "localhost"_s || host.contains('.') || host.contains(':') || end != notFound;
    if (looksLikeHost && !text.contains(isSpace)) {
        URL url { makeString("https://"_s, text) };
        if (url.isValid() && isLocal(url))
            url.setProtocol("http"_s);
        if (url.isValid() && !url.host().isEmpty())
            return { WTF::move(url), { } };
    }
    return { { }, "This is not an address, and Boosty has no search engine yet."_s };
}

ShownAddress shownAddress(const URL& url)
{
    if (url.isEmpty() || url.isAboutBlank())
        return { };
    if (url.protocolIsFile())
        return { { }, url.fileSystemPath(), { }, ShownAddress::Mark::None };
    if (!url.isValid() || !url.protocolIsInHTTPFamily())
        return { { }, makeString(url.protocol(), ':'), url.string().substring(url.protocol().length() + 1), ShownAddress::Mark::None };

    // A name before the host is no part of the site and could be made to look like one.
    auto plain = url;
    plain.removeCredentials();
    bool isSecure = url.protocolIs("https"_s);
    String visible = WTF::URLHelpers::userVisibleURL(plain.string().utf8());
    auto start = visible.find("://"_s);
    if (start == notFound)
        return { { }, visible, { }, ShownAddress::Mark::Open };
    start += 3;
    auto end = start;
    bool isInBrackets = false;
    for (; end < visible.length(); ++end) {
        auto character = visible[end];
        if (character == '[' || character == ']')
            isInBrackets = character == '[';
        else if (!isInBrackets && (character == '/' || character == '?' || character == '#' || character == ':'))
            break;
    }

    auto host = visible.substring(start, end - start);
    // The registered part is found in the name that the network knows, and has as many labels in the one that people read.
    String registered = URL::hostIsIPAddress(url.host()) ? String { } : WebCore::PublicSuffixStore::singleton().topPrivatelyControlledDomain(url.host());
    unsigned siteStart = 0;
    if (!registered.isEmpty()) {
        unsigned labels = 1;
        for (auto character : StringView { registered }.codeUnits())
            labels += character == '.';
        siteStart = host.length();
        for (; labels && siteStart; --labels) {
            auto dot = host.reverseFind('.', siteStart - 1);
            if (dot == notFound) {
                siteStart = 0;
                break;
            }
            siteStart = labels == 1 ? dot + 1 : dot;
        }
    }

    auto after = visible.substring(end);
    if (after == "/"_s)
        after = { };
    return { makeString(isSecure ? String { } : visible.left(start), host.left(siteStart)), host.substring(siteStart), WTF::move(after),
        isSecure ? ShownAddress::Mark::Secure : ShownAddress::Mark::Open };
}

} // namespace Boosty
