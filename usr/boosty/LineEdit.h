// The text of one line and what its user does to it. Offsets count UTF-16 units and stand only where a character as a reader sees it begins or ends.
#pragma once

#include <utility>
#include <wtf/text/WTFString.h>

namespace Boosty {

class LineEdit {
public:
    enum class Unit : uint8_t { Character, Word, Line };
    // Far more than any address that a server takes, and little enough to lay out again with every key.
    static constexpr unsigned longest = 32 * 1024;

    const String& text() const { return m_text; }
    unsigned caret() const { return m_caret; }
    unsigned selectionStart() const { return std::min(m_caret, m_anchor); }
    unsigned selectionEnd() const { return std::max(m_caret, m_anchor); }
    bool hasSelection() const { return m_caret != m_anchor; }
    String selectedText() const { return m_text.substring(selectionStart(), selectionEnd() - selectionStart()); }

    void setText(const String&);
    void selectAll();
    bool fits(StringView) const;
    void insert(StringView);
    void move(Unit, bool isForward, bool extends);
    void erase(Unit, bool isForward);
    void place(unsigned offset, bool extends);

private:
    unsigned next(unsigned offset, Unit, bool isForward) const;
    void eraseSelection();
    unsigned roomForInsert() const { return longest - (m_text.length() - (selectionEnd() - selectionStart())); }

    String m_text { emptyString() };
    unsigned m_caret { 0 };
    unsigned m_anchor { 0 };
};

} // namespace Boosty
