// What the user copies and pastes: text, and nothing else. Where it lies is the screen's business: on the desktop, or inside of this browser alone.
#pragma once

#include <wtf/Function.h>
#include <wtf/text/WTFString.h>

namespace Boosty {

class Clipboard {
public:
    enum class Trouble : uint8_t { None, TooLong, NoAnswer, Refused };
    struct Content {
        String text { };
        uint64_t which { 0 }; // the number that this copy got: whoever made it knows by it that nobody has copied anything since
        Trouble trouble { Trouble::None };
    };
    using Copied = Function<void(Trouble, uint64_t which)>;
    using Pasted = Function<void(Content&&)>;

    virtual ~Clipboard() = default;

    // The answer comes later, or never when the clipboard is gone; the answers come in the order of the questions.
    void copy(const String&, Copied&&);
    virtual void paste(Pasted&&) = 0;

    // Lines end in one line feed, and no other control character is left but the tabulator: a page could hide a command for a terminal among them.
    static String clean(const String&);

protected:
    virtual void put(String&&, Copied&&) = 0;

private:
    // The desktop's own limit, in bytes of UTF-8.
    static constexpr size_t most = 1024 * 1024;
};

// One that no other program sees.
class OwnClipboard : public Clipboard {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(OwnClipboard);
public:
    void paste(Pasted&&) override;

protected:
    void put(String&&, Copied&&) override;

    String m_text { emptyString() };
    uint64_t m_which { 0 };
};

} // namespace Boosty
