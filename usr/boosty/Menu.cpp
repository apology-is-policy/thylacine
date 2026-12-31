#include "config.h"
#include "Menu.h"

#include "Ink.h"
#include "Keys.h"
#include <cstdlib>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>

namespace Boosty {

// No page makes the browser measure more than this.
static constexpr unsigned longestLabel = 200;
static constexpr size_t mostMeasured = 1000;

Menu::Menu(Vector<MenuItem>&& items, int chosen, const IntRect& anchor, Seconds pause, Answer&& answer)
    : m_items(WTF::move(items))
    , m_answer(WTF::move(answer))
    , m_anchor(anchor)
    , m_pause(pause)
{
    float widest = 0;
    for (size_t i = 0; i < m_items.size(); ++i) {
        auto& label = m_items[i].label;
        if (label.length() > longestLabel)
            label = makeString(StringView { label }.left(longestLabel), u'\u2026');
        if (i < mostMeasured)
            widest = std::max(widest, Ink::width(label, Type::Words));
    }
    m_width = static_cast<int>(std::ceil(widest)) + 4 * side;
    if (chosen >= 0 && static_cast<size_t>(chosen) < m_items.size() && m_items[chosen].canBeChosen())
        m_lit = m_chosen = chosen;
}

Menu::~Menu()
{
    m_answer(m_result);
}

IntRect Menu::placeIn(const IntRect& room)
{
    if (room.height() < rowHeight + 2 || room.width() <= 2 * side || m_items.isEmpty())
        return m_rect = IntRect { };
    int bottom = std::clamp(m_anchor.maxY(), room.y(), room.maxY());
    int top = std::clamp(m_anchor.y(), room.y(), room.maxY());
    int below = room.maxY() - bottom, above = top - room.y();
    int wanted = static_cast<int>(std::min<size_t>(m_items.size(), 1000)) * rowHeight + 2;
    bool isAbove = wanted > below && above > below;
    int height = std::clamp(wanted, 0, std::max(isAbove ? above : below, 0));
    // Where the anchor is out of sight the list still has a place.
    if (height < std::min(wanted, rowHeight + 2))
        height = std::min(wanted, room.height());
    height = std::max((height - 2) / rowHeight, 0) * rowHeight + 2;
    int width = std::min(std::max(m_width, m_anchor.width()), room.width());
    int x = std::clamp(m_anchor.x(), room.x(), std::max(room.maxX() - width, room.x()));
    int y = std::clamp(isAbove ? top - height : bottom, room.y(), std::max(room.maxY() - height, room.y()));
    bool isNew = m_rect.isEmpty();
    // Who has aimed at an item aims anew when it moves.
    IntRect rect { x, y, width, height };
    if (!isNew && rect != m_rect) {
        m_shownAt = std::nullopt;
        m_button = Event::Button::None;
        m_openingPress = std::nullopt;
    }
    m_rect = rect;
    if (isNew && m_lit >= 0)
        scrollTo(m_lit - static_cast<int>(rows()) / 2);
    else
        scrollTo(m_first);
    return m_rect;
}

Menu::Did Menu::scrollTo(int first)
{
    first = std::clamp(first, 0, std::max(static_cast<int>(m_items.size()) - static_cast<int>(rows()), 0));
    return std::exchange(m_first, first) == first ? Did::Nothing : Did::Changed;
}

std::optional<size_t> Menu::itemAt(const IntPoint& point) const
{
    if (!m_rect.contains(point) || point.y() <= m_rect.y())
        return { };
    size_t row = (point.y() - m_rect.y() - 1) / rowHeight, index = m_first + row;
    return row < rows() && index < m_items.size() ? std::optional { index } : std::nullopt;
}

Menu::Did Menu::light(int index)
{
    return std::exchange(m_lit, index) == index ? Did::Nothing : Did::Changed;
}

// The next one that can be chosen, from a place on in one direction.
Menu::Did Menu::step(int from, int by)
{
    int size = m_items.size();
    for (int i = std::clamp(from, 0, std::max(size - 1, 0)); i >= 0 && i < size; i += by) {
        if (!m_items[i].canBeChosen())
            continue;
        auto did = light(i);
        int shown = rows();
        if (i < m_first)
            scrollTo(i);
        else if (i >= m_first + shown)
            scrollTo(i - shown + 1);
        return did;
    }
    return Did::Nothing;
}

bool Menu::ready(MonotonicTime when) const
{
    return m_shownAt && when - *m_shownAt >= m_pause;
}

Menu::Did Menu::choose(int index, MonotonicTime when)
{
    if (index < 0 || !m_items[index].canBeChosen() || !ready(when))
        return Did::Nothing;
    m_result = index;
    return Did::Closed;
}

Menu::Did Menu::type(char32_t character)
{
    static constexpr Seconds pause = 1_s;
    auto now = MonotonicTime::now();
    if (now - std::exchange(m_typedAt, now) > pause)
        m_typed = { };
    m_typed = makeString(m_typed, String::fromCodePoint(character));
    // One letter goes on to the next item with it, more of them stay where they fit.
    int size = m_items.size(), from = m_lit + (m_typed.length() == 1 ? 1 : 0);
    for (int i = 0; i < size; ++i) {
        int index = (std::max(from, 0) + i) % size;
        if (m_items[index].canBeChosen() && m_items[index].label.trim(isUnicodeWhitespace).startsWithIgnoringASCIICase(m_typed))
            return step(index, 1);
    }
    return Did::Nothing;
}

Menu::Did Menu::handleKey(const Event& event)
{
    int last = static_cast<int>(m_items.size()) - 1, page = std::max<int>(rows() - 1, 1);
    switch (event.place) {
    case Escape:
    case TabKey:
        return Did::Closed;
    case Enter:
    case KeypadEnter:
        return event.isRepeat ? Did::Nothing : choose(m_lit, event.when);
    case Up:
        return m_lit < 0 ? step(last, -1) : m_lit ? step(m_lit - 1, -1) : Did::Nothing;
    case Down:
        return m_lit < last ? step(m_lit + 1, 1) : Did::Nothing;
    case PageUp:
        return step(m_lit - page, m_lit - page > 0 ? -1 : 1);
    case PageDown:
        return step(m_lit + page, m_lit + page < last ? 1 : -1);
    case Home:
        return step(0, 1);
    case End:
        return step(last, -1);
    default:
        // A space chooses, but in the middle of a word it belongs to the word.
        if (event.character == ' ' && (m_typed.isEmpty() || MonotonicTime::now() - m_typedAt > 1_s))
            return event.isRepeat ? Did::Nothing : choose(m_lit, event.when);
        return event.character >= ' ' && event.character != 0x7F ? type(event.character) : Did::Nothing;
    }
}

Menu::Did Menu::handleMove(const IntPoint& point)
{
    if (auto before = std::exchange(m_pointer, point); before && *before == point)
        return Did::Nothing;
    auto index = itemAt(point);
    return index && m_items[*index].canBeChosen() ? light(*index) : Did::Nothing;
}

void Menu::openedBy(Event::Button button, const IntPoint& point)
{
    m_button = button;
    m_openingPress = point;
}

void Menu::handlePress(const Event& event)
{
    m_openingPress = std::nullopt;
    m_button = Event::Button::None;
    if (ready(event.when))
        m_button = event.button;
    else if (m_shownAt && event.when > *m_shownAt)
        m_shownAt = event.when;
}

Menu::Did Menu::handleRelease(const Event& event)
{
    if (event.button == Event::Button::None || event.button != m_button)
        return Did::Nothing;
    m_button = Event::Button::None;
    // The press that opened the list may end in a drag to a different place.
    if (auto opening = std::exchange(m_openingPress, std::nullopt)) {
        static constexpr int farthest = 4;
        if (std::abs(static_cast<int64_t>(event.position.x()) - opening->x()) <= farthest
            && std::abs(static_cast<int64_t>(event.position.y()) - opening->y()) <= farthest)
            return Did::Nothing;
    }
    auto index = itemAt(event.position);
    return index ? choose(*index, event.when) : Did::Nothing;
}

Menu::Did Menu::handleWheel(int notches)
{
    return scrollTo(m_first - 3 * notches);
}

void Menu::wasShown()
{
    if (!m_shownAt)
        m_shownAt = MonotonicTime::now();
}

void Menu::paint(Ink& ink, const Colors& colors)
{
    ink.fill(m_rect, colors.lifted);
    ink.frame(m_rect, colors.accent);
    int size = m_items.size(), shown = rows();
    bool isLonger = size > shown;
    for (int row = 0; row < shown && m_first + row < size; ++row) {
        auto& item = m_items[m_first + row];
        IntRect line { m_rect.x() + 1, m_rect.y() + 1 + row * rowHeight, m_rect.width() - 2, rowHeight };
        if (item.isSeparator) {
            ink.fill({ line.x() + side, line.y() + rowHeight / 2, line.width() - 2 * side, 1 }, colors.line);
            continue;
        }
        if (m_first + row == m_lit)
            ink.fill(line, colors.selection);
        if (m_first + row == m_chosen)
            ink.fill({ line.x(), line.y() + 4, 2, rowHeight - 8 }, colors.accent);
        int in = item.isInGroup ? 2 * side : side;
        auto color = item.isHeading ? colors.quiet : item.isEnabled ? colors.ink : colors.off;
        ink.text(item.label, { line.x() + in, line.y(), line.width() - in - side, rowHeight }, item.isHeading ? Type::Tab : Type::Words, color);
    }
    if (isLonger) {
        int track = m_rect.height() - 2, length = std::max(track * shown / size, 12);
        ink.fill({ m_rect.maxX() - 4, m_rect.y() + 1 + (track - length) * m_first / std::max(size - shown, 1), 3, length }, colors.dim);
    }
}

String Menu::state() const
{
    if (!m_shownAt)
        return { };
    StringBuilder words;
    words.append(m_first + 1, '|', m_lit + 1, '|');
    for (size_t i = 0; i < std::min<size_t>(m_items.size(), 20); ++i) {
        auto& item = m_items[i];
        words.append(i ? "/"_s : ""_s);
        if (item.isSeparator)
            words.append('-');
        else if (item.isHeading)
            words.append(item.label, ':');
        else if (!item.isEnabled)
            words.append('(', item.label, ')');
        else
            words.append(item.label);
    }
    return words.toString();
}

} // namespace Boosty
