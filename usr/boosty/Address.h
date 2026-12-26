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
Destination destinationFor(const String& typed);

// The site is what a user has to be able to trust: the part of a host's name that somebody had to register. It is shown in full ink and the rest dimmed.
struct ShownAddress {
    enum class Mark : uint8_t { None, Secure, Open };
    String before;
    String site;
    String after;
    Mark mark { Mark::None };
};
ShownAddress shownAddress(const WTF::URL&);

} // namespace Boosty
