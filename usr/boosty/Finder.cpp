#include "config.h"
#include "Finder.h"

#include "Keys.h"
#include <cmath>
#include <wtf/text/MakeString.h>

namespace Boosty {

Finder::Finder(const String& words, Look&& look)
    : m_look(WTF::move(look))
{
    m_edit.setText(words);
    m_edit.selectAll();
}

void Finder::takeKeys()
{
    m_hasKeys = true;
    m_edit.selectAll();
}

auto Finder::goOn(bool isBackwards) -> Did
{
    if (!words().isEmpty())
        m_look(words(), isBackwards);
    return Did::Nothing;
}

auto Finder::handleKey(const Event& event) -> Did
{
    switch (event.place) {
    case Escape:
        return Did::Closed;
    case Enter:
    case KeypadEnter:
        return goOn(event.modifiers & Modifier::Shift);
    }
    auto before = words();
    if (!write(m_edit, event))
        return Did::Nothing;
    if (words() != before) {
        m_found = emptyString();
        m_look(words(), false);
    }
    return Did::Changed;
}

auto Finder::handlePress(const IntPoint& point, bool extends) -> Did
{
    for (int i = 0; i < signs; ++i) {
        if (signRect(i).contains(point))
            return i == signs - 1 ? Did::Closed : goOn(!i);
    }
    if (!m_hasKeys)
        takeKeys();
    else if (fieldRect().contains(point))
        m_edit.place(Ink::offsetAt(words(), Type::Address, point.x() - textRect().x() + scrolled()), extends);
    return Did::Changed;
}

auto Finder::wasFound(const String& words, unsigned count, int index) -> Did
{
    // It may be about words that the user has changed since.
    if (words != m_edit.text())
        return Did::Nothing;
    if (!count)
        m_found = "not here"_s;
    else if (count > most)
        m_found = makeString("more than "_s, most);
    else if (index >= 0 && static_cast<unsigned>(index) < count)
        m_found = makeString(index + 1, " of "_s, count);
    else
        m_found = makeString(count, " here"_s);
    return Did::Changed;
}

IntRect Finder::placeIn(const IntRect& room)
{
    static constexpr int height = 30;
    int width = std::clamp(room.width() - 16, 0, widest);
    m_rect = { room.maxX() - 8 - width, room.y(), width, std::clamp(room.height(), 0, height) };
    return m_rect;
}

IntRect Finder::signRect(int index) const
{
    return { m_rect.maxX() - side - (signs - index) * signWidth, m_rect.y() + 2, signWidth, 26 };
}

IntRect Finder::fieldRect() const
{
    return { m_rect.x() + side, m_rect.y() + 3, std::max(m_rect.width() - 2 * side - foundWidth - signs * signWidth, 0), 24 };
}

IntRect Finder::textRect() const
{
    auto field = fieldRect();
    return { field.x() + 6, field.y() + 1, std::max(field.width() - 12, 1), field.height() - 2 };
}

int Finder::scrolled() const
{
    int caret = std::ceil(Ink::width(StringView { words() }.left(m_edit.caret()), Type::Address));
    return std::max(caret + 2 - textRect().width(), 0);
}

void Finder::paint(Ink& ink, const Colors& colors, bool isActive)
{
    isActive &= m_hasKeys;
    ink.fill(m_rect, colors.lifted);
    ink.frame(m_rect, isActive ? colors.accent : colors.line);
    auto field = fieldRect(), text = textRect();
    ink.fill(field, colors.field);
    ink.frame(field, colors.line);
    int out = scrolled();
    auto at = [&](unsigned offset) {
        return text.x() - out + static_cast<int>(std::round(Ink::width(StringView { words() }.left(offset), Type::Address)));
    };
    if (isActive && m_edit.hasSelection()) {
        int from = std::max(at(m_edit.selectionStart()), text.x()), to = std::min(at(m_edit.selectionEnd()), text.maxX());
        ink.fill({ from, text.y() + 3, std::max(to - from, 0), text.height() - 6 }, colors.selection);
    }
    if (words().isEmpty())
        ink.text("Find in this page"_s, text, Type::Address, colors.dim);
    ink.line(words(), text, out, Type::Address, colors.ink);
    if (isActive)
        ink.fill({ std::min(at(m_edit.caret()), text.maxX() - 1), text.y() + 3, 1, text.height() - 6 }, colors.accent);

    ink.text(m_found, { field.maxX() + 8, m_rect.y(), foundWidth - 8, m_rect.height() }, Type::Tab, m_found == "not here"_s ? colors.warning : colors.quiet);
    static constexpr Ink::Sign shown[] = { Ink::Sign::Back, Ink::Sign::Forward, Ink::Sign::Stop };
    for (int i = 0; i < signs; ++i)
        ink.sign(shown[i], signRect(i), i == signs - 1 || !words().isEmpty() ? colors.quiet : colors.off);
    m_painted = makeString(words(), '|', m_found, '|', m_hasKeys ? "keys"_s : ""_s);
}

} // namespace Boosty
