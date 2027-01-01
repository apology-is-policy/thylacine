#include "config.h"
#include "Address.h"

#include <WebCore/PublicSuffixStore.h>
#include <array>
#include <fcntl.h>
#include <optional>
#include <stdlib.h>
#include <string_view>
#include <sys/stat.h>
#include <unicode/uchar.h>
#include <unistd.h>
#include <wtf/URLHelpers.h>
#include <wtf/text/CString.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/text/StringToIntegerConversion.h>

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
    // Somebody who writes "error: no such file" has words.
    return colon + 1 == text.length() || !(isASCIIDigit(text[colon + 1]) || isSpace(text[colon + 1]));
}

// The four numbers of an address like 192.168.0.1, and nothing for any other text.
static std::optional<std::array<unsigned, 4>> numbersOf(StringView host)
{
    std::array<unsigned, 4> numbers { };
    size_t count = 0;
    for (auto part : host.splitAllowingEmptyEntries('.')) {
        auto number = part.length() <= 3 ? parseInteger<uint8_t>(part) : std::nullopt;
        if (!number || count == numbers.size())
            return std::nullopt;
        numbers[count++] = *number;
    }
    return count == numbers.size() ? std::optional { numbers } : std::nullopt;
}

// This machine, or one in the same house: nobody has a certificate for these, and what goes there does not cross the world.
static bool isLocal(const URL& url)
{
    auto host = url.host();
    if (host == "localhost"_s || host.endsWith(".localhost"_s) || host == "[::1]"_s)
        return true;
    if (auto numbers = numbersOf(host)) {
        auto [first, second, third, fourth] = *numbers;
        return first == 127 || first == 10 || (first == 172 && second >= 16 && second < 32) || (first == 192 && second == 168) || (first == 169 && second == 254);
    }
    // fc00::/7 and fe80::/10; the first number is written out with its four digits.
    if (!host.startsWith('[') || host.find(':') != 5)
        return false;
    return host.startsWith("[fc"_s) || host.startsWith("[fd"_s) || host.startsWith("[fe8"_s) || host.startsWith("[fe9"_s) || host.startsWith("[fea"_s) || host.startsWith("[feb"_s);
}

// "3.14" is a number, although the engine would make the address 3.0.0.14 of it.
static bool isNumber(StringView host)
{
    if (auto colon = host.find(':'); colon != notFound)
        host = host.left(colon);
    for (auto character : host.codeUnits()) {
        if (!isASCIIDigit(character) && character != '.')
            return false;
    }
    return !numbersOf(host);
}

// What stands behind "search" in ~/lib/boosty, a file of lines with a word and its value. Null when nothing does.
static String searchAddress()
{
    auto* home = getenv("HOME");
    if (!home || *home != '/')
        return { };
    int file = open(makeString(String::fromUTF8(home), "/lib/boosty"_s).utf8().data(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (file < 0)
        return { };
    std::array<char, 16 * 1024> text;
    size_t length = 0;
    struct stat status;
    if (!fstat(file, &status) && S_ISREG(status.st_mode)) {
        for (ssize_t count; length < text.size() && (count = read(file, text.data() + length, text.size() - length)) > 0;)
            length += count;
    }
    close(file);

    for (std::string_view rest { text.data(), length }; !rest.empty();) {
        auto line = rest.substr(0, rest.find('\n'));
        rest.remove_prefix(std::min(line.size() + 1, rest.size()));
        static constexpr std::string_view name { "search" };
        if (line.starts_with(name) && line.size() > name.size() && (line[name.size()] == ' ' || line[name.size()] == '\t'))
            return String::fromUTF8(std::span { line }.subspan(name.size())).trim(isSpace);
    }
    return { };
}

// Every character that could end the words, or begin another part of the address.
static String escapedForQuery(const String& words)
{
    StringBuilder escaped;
    auto bytes = words.utf8();
    for (auto byte : byteCast<uint8_t>(bytes.span())) {
        if (isASCIIAlphanumeric(byte) || byte == '-' || byte == '.' || byte == '_' || byte == '~')
            escaped.append(static_cast<char>(byte));
        else
            escaped.append('%', hex(byte, 2));
    }
    return escaped.toString();
}

static Destination searchFor(const String& words)
{
    auto address = searchAddress();
    if (address.isEmpty())
        return { { }, "This is not an address, and no search engine is named. A line in ~/lib/boosty does that: search https://example.org/?q=%s"_s };

    // The words may not choose the site that they go to.
    auto place = address.find("%s"_s);
    auto host = address.find("://"_s);
    auto end = host == notFound ? notFound : address.find([](char16_t character) {
        return character == '/' || character == '?' || character == '#';
    }, host + 3);
    if (place != notFound && end != notFound && end < place && address.find("%s"_s, place + 2) == notFound) {
        URL url { makeString(StringView { address }.left(place), escapedForQuery(words), StringView { address }.substring(place + 2)) };
        if (url.isValid() && !url.host().isEmpty() && (url.protocolIs("https"_s) || (url.protocolIs("http"_s) && isLocal(url))))
            return { WTF::move(url), { } };
    }
    return { { }, "The search engine in ~/lib/boosty has to be a https address with one %s in it, behind the name of the site."_s };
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

    // One word is an address when something in it says so; the end of "what?" and of "c#" does not. Nobody else is asked to find out.
    auto end = text.find([](char16_t character) {
        return character == '/' || character == '?' || character == '#';
    });
    auto host = StringView { text }.left(end == notFound ? text.length() : end);
    bool looksLikeHost = host == "localhost"_s || host.contains('.') || host.contains(':') || (end != notFound && text[end] == '/');
    if (looksLikeHost && !isNumber(host) && !text.contains(isSpace)) {
        URL url { makeString("https://"_s, text) };
        if (url.isValid() && isLocal(url))
            url.setProtocol("http"_s);
        if (url.isValid() && !url.host().isEmpty())
            return { WTF::move(url), { } };
    }
    return searchFor(text);
}

static constexpr char32_t dropped = 0xFFFD;

String oneLine(const String& text, char32_t standIn)
{
    StringBuilder result;
    for (auto character : StringView { text }.codePoints()) {
        auto type = u_charType(character);
        if (type == U_CONTROL_CHAR || type == U_LINE_SEPARATOR || type == U_PARAGRAPH_SEPARATOR)
            result.append(standIn ? standIn : U' ');
        else if (!u_hasBinaryProperty(character, UCHAR_BIDI_CONTROL) && type != U_SURROGATE)
            result.append(character);
        else if (standIn)
            result.append(standIn);
    }
    return standIn ? result.toString() : result.toString().trim(isSpace);
}

String siteOf(const String& address)
{
    if (address.startsWithIgnoringASCIICase("data:"_s))
        return { };
    return URL { address }.protocolIsInHTTPFamily() || address.length() > longestShown ? shownAddress(address).site : String { };
}

ShownAddress shownAddress(const String& address)
{
    if (address.isEmpty())
        return { };
    bool isCut = address.length() > longestShown;
    auto text = address.left(longestShown);
    URL url { text };
    if (!url.isValid())
        return { { }, oneLine(text, dropped), { }, ShownAddress::Mark::None };
    if (url.isAboutBlank())
        return { { }, "about:blank"_s, { }, ShownAddress::Mark::None };
    if (url.protocolIsFile())
        return { { }, oneLine(url.fileSystemPath(), dropped), { }, ShownAddress::Mark::None };
    if (!url.protocolIsInHTTPFamily())
        return { { }, makeString(url.protocol(), ':'), oneLine(text.substring(url.protocol().length() + 1), dropped), ShownAddress::Mark::None };
    // The name of the site ends it, so a name that was cut would be another one's.
    if (isCut && text.find('/', text.find("://"_s) + 3) == notFound)
        return { { }, "an address that is too long to show"_s, { }, ShownAddress::Mark::None };

    // A name before the host is no part of the site and could be made to look like one.
    auto plain = url;
    plain.removeCredentials();
    bool isSecure = url.protocolIs("https"_s);
    String visible = oneLine(WTF::URLHelpers::userVisibleURL(plain.string().utf8()), dropped);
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
