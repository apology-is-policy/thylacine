// What a user writes into the address line, and what the address line shows of a page's address.
#pragma once

#include <wtf/URL.h>
#include <wtf/text/WTFString.h>

namespace Boosty {

// Either an address, or what the user is told about the words that are none.
struct Destination {
    WTF::URL url;
    String problem;
};
// Words that are no address go to the search engine that the user has named in ~/lib/boosty, and to nobody as long as none is named there.
Destination destinationFor(const String& typed);

// The site is what a user has to be able to trust: the part of a host's name that somebody had to register. It is shown in full ink and the rest dimmed.
struct ShownAddress {
    enum class Mark : uint8_t { None, Secure, Open };
    String before;
    String site;
    String after;
    Mark mark { Mark::None };
};
// An address may be as long as a page likes. What is longer than this is cut, so that nothing here takes long.
constexpr unsigned longestShown = 4096;
ShownAddress shownAddress(const String& address);
// The website alone, and nothing for what is of none. An address that is longer than longestShown is handed over with one character more, never cut to it: its end may be what names the site.
String siteOf(const String& address);

// Somebody else's words for one line of the browser's: nothing in them breaks the line or turns the text around them. Where the place of what was
// dropped matters, a stand-in is put there.
String oneLine(const String&, char32_t standIn = 0);

} // namespace Boosty
