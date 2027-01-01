#include "config.h"
#include "LineEdit.h"

#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/text/TextBreakIterator.h>

namespace Boosty {

// The words of an address are what stands between its signs.
static bool isInWord(char16_t character)
{
    return !isASCII(character) || isASCIIAlphanumeric(character) || character == '_';
}

unsigned LineEdit::next(unsigned offset, Unit unit, bool isForward) const
{
    if (unit == Unit::Line)
        return isForward ? m_text.length() : 0;

    if (unit == Unit::Character) {
        WTF::NonSharedCharacterBreakIterator iterator { m_text };
        int found = isForward ? ubrk_following(iterator, offset) : ubrk_preceding(iterator, offset);
        return found == UBRK_DONE ? (isForward ? m_text.length() : 0) : found;
    }

    if (isForward) {
        while (offset < m_text.length() && !isInWord(m_text[offset]))
            ++offset;
        while (offset < m_text.length() && isInWord(m_text[offset]))
            ++offset;
    } else {
        while (offset && !isInWord(m_text[offset - 1]))
            --offset;
        while (offset && isInWord(m_text[offset - 1]))
            --offset;
    }
    return offset;
}

void LineEdit::setText(const String& text)
{
    m_text = text.isNull() ? emptyString() : text.left(longest);
    m_caret = m_anchor = m_text.length();
}

void LineEdit::selectAll()
{
    m_anchor = 0;
    m_caret = m_text.length();
}

void LineEdit::eraseSelection()
{
    auto start = selectionStart();
    m_text = makeString(StringView { m_text }.left(start), StringView { m_text }.substring(selectionEnd()));
    m_caret = m_anchor = start;
}

// Pasted lines can contain separators or characters that nobody sees.
static bool keepInLine(char32_t character)
{
    auto type = u_charType(character);
    return type != U_CONTROL_CHAR && type != U_FORMAT_CHAR && type != U_LINE_SEPARATOR && type != U_PARAGRAPH_SEPARATOR && type != U_SURROGATE;
}

bool LineEdit::fits(StringView text) const
{
    auto room = roomForInsert();
    if (text.length() <= room)
        return true;
    unsigned length = 0;
    for (auto character : text.codePoints()) {
        if (keepInLine(character))
            length += character > 0xFFFF ? 2 : 1;
        if (length > room)
            return false;
    }
    return true;
}

void LineEdit::insert(StringView text)
{
    StringBuilder kept;
    for (auto character : text.codePoints()) {
        if (keepInLine(character))
            kept.append(character);
    }
    // Preserve the text and both ends of the selection if nothing can be inserted.
    if (!kept.length() || kept.length() > roomForInsert())
        return;
    eraseSelection();
    m_text = makeString(StringView { m_text }.left(m_caret), kept.toString(), StringView { m_text }.substring(m_caret));
    m_caret = m_anchor = m_caret + kept.length();
}

void LineEdit::move(Unit unit, bool isForward, bool extends)
{
    // Without Shift a selection is left at its end, and the step begins with the next key.
    if (hasSelection() && !extends && unit == Unit::Character)
        m_caret = isForward ? selectionEnd() : selectionStart();
    else
        m_caret = next(m_caret, unit, isForward);
    if (!extends)
        m_anchor = m_caret;
}

void LineEdit::erase(Unit unit, bool isForward)
{
    if (!hasSelection())
        m_caret = next(m_caret, unit, isForward);
    eraseSelection();
}

void LineEdit::place(unsigned offset, bool extends)
{
    offset = std::min(offset, m_text.length());
    WTF::NonSharedCharacterBreakIterator iterator { m_text };
    m_caret = offset && !ubrk_isBoundary(iterator, offset) ? next(offset, Unit::Character, false) : offset;
    if (!extends)
        m_anchor = m_caret;
}

} // namespace Boosty
