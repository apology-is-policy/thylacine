#include "config.h"
#include "Sheet.h"

#include "Address.h"
#include "Keys.h"
#include <cmath>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>

namespace Boosty {

static constexpr int side = 14, lineHeight = 20, fieldHeight = 26, nameWidth = 90, chipHeight = 24, gap = 10;
static constexpr unsigned longestWords = 2000;
static constexpr size_t mostLines = 10;

static Vector<String> linesOf(const String& words, int width, size_t room)
{
    Vector<String> lines;
    if (!room || words.isEmpty())
        return lines;
    size_t limit = std::min(room, mostLines);
    bool isCut = words.length() > longestWords;
    for (auto part : StringView { words }.left(longestWords).splitAllowingEmptyEntries('\n')) {
        auto wrapped = Ink::linesOf(oneLine(part.toString()), Type::Words, width, limit + 1 - lines.size());
        if (wrapped.isEmpty())
            wrapped.append(emptyString());
        lines.appendVector(WTF::move(wrapped));
        // No page fills the window with its words, nor with nothing.
        if (lines.size() > limit)
            break;
    }
    while (!lines.isEmpty() && lines.last().isEmpty())
        lines.removeLast();
    if (lines.size() > limit) {
        lines.shrink(limit);
        isCut = true;
    }
    if (isCut) {
        if (lines.size() == room)
            lines.removeLast();
        lines.append(u"\u2026"_str);
    }
    return lines;
}

Sheet::Sheet(Question&& question)
    : m_question(WTF::move(question))
{
    for (auto& field : m_question.fields) {
        LineEdit edit;
        edit.setText(field.text);
        if (!field.isBeginning)
            edit.selectAll();
        m_edits.append(WTF::move(edit));
    }
    if (m_question.files && !m_edits.isEmpty())
        m_question.files->begin(m_edits[0].text());
}

Sheet::~Sheet()
{
    if (m_question.answer)
        m_question.answer(WTF::move(m_answer).value_or(Answer { }));
}

Question Sheet::takeFileQuestion()
{
    ASSERT(m_question.outlivesPage && !m_answer);
    // Keep what the user has typed. A new box starts its own visibility pause.
    m_question.fields[0].text = m_edits[0].text();
    return WTF::move(m_question);
}

// Who writes into a page, or clicks in it, does not answer a box that jumps up under their hands: it takes nothing until they have paused.
static constexpr Seconds pause = 500_ms;

bool Sheet::takesAnswers(MonotonicTime when) const
{
    return m_shownAt && when - *m_shownAt >= pause;
}

// A notice that comes or goes moves the box. Who writes in it goes on, and who aims at a button aims anew.
bool Sheet::takesClicks(MonotonicTime when) const
{
    return takesAnswers(when) && when - m_movedAt >= pause;
}

void Sheet::wasShown(const IntPoint& place)
{
    if (m_shownAt && place == m_place)
        return;
    m_place = place;
    m_movedAt = MonotonicTime::now();
    if (!m_shownAt)
        m_shownAt = m_movedAt;
}

void Sheet::isShownAnew(MonotonicTime when)
{
    if (m_shownAt && when > *m_shownAt)
        m_shownAt = when;
}

Sheet::Did Sheet::answer(Part part)
{
    if (m_answer)
        return Did::Nothing;
    Answer answer { part == Part::Yes, part == Part::Silence, { }, true };
    if (answer.isYes) {
        for (auto& edit : m_edits)
            answer.fields.append(edit.text());
    }
    m_answer = WTF::move(answer);
    return Did::Answered;
}

// What is lit is one of those that the user sees. Others may have come since.
void Sheet::lookAfterOffers()
{
    if (m_question.files && std::exchange(m_offersVersion, m_question.files->version()) != m_question.files->version())
        m_offer = notFound;
}

size_t Sheet::offersInSight(const Layout& layout) const
{
    // The last line says how many more there are.
    return m_question.files && !layout.offers.isEmpty() ? std::min(m_question.files->offers().size(), layout.offers.size() - 1) : 0;
}

// It stands in the field from then on. What lies in a directory is looked up.
void Sheet::takeOffer(size_t index)
{
    auto& files = *m_question.files;
    auto offer = files.offers()[index];
    m_edits[0].setText(Chooser::with(m_edits[0].text(), offer));
    m_offer = notFound;
    files.look(m_edits[0].text());
}

Sheet::Did Sheet::handleKey(const Event& event)
{
    if (!takesAnswers(event.when)) {
        isShownAnew(event.when);
        return Did::Nothing;
    }
    lookAfterOffers();
    if (auto* files = m_question.files.get(); files && !event.modifiers) {
        size_t there = offersInSight(layoutFor(m_width, m_height));
        bool isChosen = m_offer < there;
        switch (event.place) {
        case Down:
            m_offer = isChosen ? std::min(m_offer + 1, there - 1) : there ? 0 : notFound;
            return Did::Changed;
        case Up:
            m_offer = isChosen && m_offer ? m_offer - 1 : notFound;
            return Did::Changed;
        case TabKey:
            if (there)
                takeOffer(isChosen ? m_offer : 0);
            return Did::Changed;
        case Enter:
        case KeypadEnter:
            if (event.isRepeat || !isChosen)
                break;
            if (bool isDirectory = files->offers()[m_offer].isDirectory; takeOffer(m_offer), isDirectory)
                return Did::Changed;
            break;
        }
    }
    if (event.isRepeat && (event.place == Escape || event.place == Enter || event.place == KeypadEnter || event.place == TabKey))
        return Did::Nothing;
    switch (event.place) {
    case Escape:
        return answer(m_question.no.isNull() ? Part::Yes : Part::No);
    case Enter:
    case KeypadEnter:
        if (event.modifiers & Modifier::Control)
            return m_question.maySilence ? answer(Part::Silence) : Did::Nothing;
        // Name first, then the password.
        if (m_field + 1 < m_edits.size()) {
            ++m_field;
            return Did::Changed;
        }
        return answer(Part::Yes);
    case TabKey:
        if (m_edits.size() < 2)
            return Did::Nothing;
        m_field = (m_field + (event.modifiers & Modifier::Shift ? m_edits.size() - 1 : 1)) % m_edits.size();
        m_edits[m_field].selectAll();
        return Did::Changed;
    default:
        if (m_edits.isEmpty() || !write(m_edits[m_field], event))
            return Did::Nothing;
        if (m_question.files) {
            m_offer = notFound;
            m_question.files->look(m_edits[0].text());
        }
        return Did::Changed;
    }
}

Sheet::Did Sheet::handleClick(const IntPoint& point, const IntPoint& place, bool extends, MonotonicTime when)
{
    // A notice can change the hit test before the next paint. No press answers at an unseen place.
    if (place != m_place || !takesClicks(when)) {
        isShownAnew(when);
        return Did::Nothing;
    }
    auto& layout = layoutFor(m_width, m_height);
    for (auto& chip : layout.chips) {
        if (chip.rect.contains(point))
            return answer(chip.part);
    }
    for (size_t i = 0; i < offersInSight(layout); ++i) {
        if (!layout.offers[i].contains(point))
            continue;
        // The user has aimed at what stood there.
        if (m_offersVersion != m_question.files->version())
            return Did::Nothing;
        takeOffer(i);
        return Did::Changed;
    }
    for (size_t i = 0; i < layout.fields.size(); ++i) {
        auto& rect = layout.fields[i];
        if (!rect.contains(point))
            continue;
        m_field = i;
        m_edits[i].place(Ink::offsetAt(shownText(i), Type::Address, point.x() - rect.x() - 6 + scrolled(i, rect.width() - 12)), extends);
        return Did::Changed;
    }
    return Did::Nothing;
}

const Sheet::Layout& Sheet::layoutFor(int width, int room) const
{
    // heightFor gets all the available room. Paint, hit testing and state see the height it used.
    if (!m_layout || m_layout->width != width || (m_layout->room != room && (m_layout->height != room || room > m_layout->room)))
        m_layout = makeLayout(width, room);
    return *m_layout;
}

Sheet::Layout Sheet::makeLayout(int width, int room) const
{
    Layout layout;
    layout.width = width;
    layout.room = room;
    int inner = std::max(width - 2 * side, 1);
    // Keep the words around a site name, and both ends of a name too long for a line.
    StringBuilder who;
    for (auto word : StringView { m_question.who }.split(' ')) {
        if (!who.isEmpty())
            who.append(' ');
        who.append(Ink::width(word, Type::Site) > inner ? Ink::shortenedInMiddle(word.toString(), Type::Site, inner) : word.toString());
    }
    layout.who = who.toString();
    layout.names = Ink::linesOf(layout.who, Type::Site, inner);
    layout.warnings = Ink::linesOf(m_question.warning, Type::Tab, inner);
    for (auto& line : layout.names)
        layout.nameCut |= Ink::width(line, Type::Site) > inner;
    for (auto& line : layout.warnings)
        layout.warningCut |= Ink::width(line, Type::Tab) > inner;
    int y = gap + static_cast<int>(layout.names.size()) * lineHeight;
    layout.nameCut |= y > room || (!m_question.who.isEmpty() && layout.who.isEmpty());

    // Lay out the buttons relative to their first row before giving the page any space.
    int x = side, row = 0;
    auto add = [&](Part part, ASCIILiteral key, const String& label) {
        int chipWidth = 24 + std::ceil(Ink::width(String { key }, Type::Tab) + Ink::width(label, Type::OpenTab));
        if (x != side && x + chipWidth > width - side) {
            x = side;
            row += chipHeight + gap;
        }
        layout.chips.append({ part, key, label, { x, row, chipWidth, chipHeight } });
        x += chipWidth + gap;
    };
    add(Part::Yes, "Enter"_s, m_question.yes);
    if (!m_question.no.isNull())
        add(Part::No, "Esc"_s, m_question.no);
    if (m_question.maySilence)
        add(Part::Silence, "Ctrl+Enter"_s, "No more of these"_s);

    int warningHeight = layout.warnings.isEmpty() ? 0 : 4 + static_cast<int>(layout.warnings.size()) * lineHeight;
    int fixed = y + warningHeight + static_cast<int>(m_edits.size()) * (6 + fieldHeight) + gap + row + chipHeight + gap;
    int offers = m_question.files && !m_edits.isEmpty() ? Chooser::mostOffers + 1 : 0;
    if (offers) {
        fixed += 4;
        offers = std::clamp((room - fixed) / lineHeight, 0, offers);
    }
    int most = std::max((room - fixed - offers * lineHeight - 4) / lineHeight, 0);
    layout.lines = linesOf(m_question.words, inner, most);
    if (!layout.lines.isEmpty()) {
        layout.linesTop = y += 4;
        y += static_cast<int>(layout.lines.size()) * lineHeight;
    }
    if (warningHeight) {
        layout.warningTop = y + 4;
        y += warningHeight;
        layout.warningCut |= y > room;
    }
    for (size_t i = 0; i < m_edits.size(); ++i) {
        int left = side + (m_question.fields[i].name.isEmpty() ? 0 : nameWidth);
        layout.fields.append({ left, y + 6, std::max(width - side - left, 1), fieldHeight });
        y += 6 + fieldHeight;
    }
    // Always as many, or the buttons below would move away from under the pointer.
    if (m_question.files && !layout.fields.isEmpty()) {
        auto& field = layout.fields.first();
        y += 4;
        for (int i = 0; i < offers; ++i, y += lineHeight)
            layout.offers.append({ field.x(), y, field.width(), lineHeight });
    }
    y += gap;
    for (auto& chip : layout.chips)
        chip.rect.move(0, y);
    layout.height = y + row + chipHeight + gap;
    return layout;
}

int Sheet::heightFor(int width, int room) const
{
    return layoutFor(width, room).height;
}

String Sheet::shownText(size_t field) const
{
    auto& text = m_edits[field].text();
    if (!m_question.fields[field].isSecret)
        return text;
    // One for each unit, so that every place in the text has its place on the line.
    StringBuilder dots;
    for (unsigned i = 0; i < text.length(); ++i)
        dots.append(u'\u2022');
    return dots.toString();
}

int Sheet::scrolled(size_t field, int width) const
{
    int caret = std::ceil(Ink::width(StringView { shownText(field) }.left(m_edits[field].caret()), Type::Address));
    return std::max(caret + 2 - width, 0);
}

void Sheet::paint(Ink& ink, const IntRect& box, const Colors& colors, bool isActive)
{
    m_width = box.width();
    m_height = box.height();
    lookAfterOffers();
    auto& layout = layoutFor(m_width, m_height);
    auto placed = [&](IntRect rect) {
        rect.move(box.x(), box.y());
        return rect;
    };
    int inner = std::max(m_width - 2 * side, 1);
    ink.fill(box, colors.lifted);
    ink.frame(box, colors.accent);
    int y = gap;
    for (auto& line : layout.names) {
        ink.text(line, placed({ side, y, inner, lineHeight }), Type::Site, colors.ink);
        y += lineHeight;
    }
    y = layout.linesTop;
    for (auto& line : layout.lines) {
        ink.text(line, placed({ side, y, inner, lineHeight }), Type::Words, colors.quiet);
        y += lineHeight;
    }
    y = layout.warningTop;
    for (auto& line : layout.warnings) {
        ink.text(line, placed({ side, y, inner, lineHeight }), Type::Tab, colors.warning);
        y += lineHeight;
    }

    for (size_t i = 0; i < layout.fields.size(); ++i) {
        auto rect = placed(layout.fields[i]);
        auto& edit = m_edits[i];
        bool isWritten = i == m_field;
        if (auto& name = m_question.fields[i].name; !name.isEmpty())
            ink.text(name, placed({ side, layout.fields[i].y(), nameWidth - 8, fieldHeight }), Type::Tab, colors.quiet);
        ink.fill(rect, colors.field);
        ink.frame(rect, isWritten && isActive ? colors.accent : colors.line);
        IntRect text { rect.x() + 6, rect.y(), std::max(rect.width() - 12, 1), rect.height() };
        auto shown = shownText(i);
        int out = scrolled(i, text.width());
        auto at = [&](unsigned offset) {
            return text.x() - out + static_cast<int>(std::round(Ink::width(StringView { shown }.left(offset), Type::Address)));
        };
        if (isWritten && edit.hasSelection()) {
            int from = std::max(at(edit.selectionStart()), text.x()), to = std::min(at(edit.selectionEnd()), text.maxX());
            ink.fill({ from, text.y() + 4, std::max(to - from, 0), text.height() - 8 }, colors.selection);
        }
        ink.line(shown, text, out, Type::Address, colors.ink);
        if (isWritten && isActive)
            ink.fill({ std::min(at(edit.caret()), text.maxX() - 1), text.y() + 4, 1, text.height() - 8 }, colors.accent);
    }

    if (m_question.files) {
        auto& offers = m_question.files->offers();
        size_t inSight = offersInSight(layout);
        for (size_t i = 0; i < inSight; ++i) {
            auto rect = placed(layout.offers[i]);
            if (i == m_offer)
                ink.fill(rect, colors.selection);
            ink.text(makeString(oneLine(offers[i].name), offers[i].isDirectory ? "/"_s : ""_s), { rect.x() + 6, rect.y(), std::max(rect.width() - 12, 1), rect.height() }, Type::Address, colors.ink);
        }
        if (auto more = m_question.files->more() + offers.size() - inSight; more && !layout.offers.isEmpty()) {
            auto rect = placed(layout.offers.last());
            ink.text(makeString("and "_s, more, " more"_s), { rect.x() + 6, rect.y(), std::max(rect.width() - 12, 1), rect.height() }, Type::Tab, colors.dim);
        }
    }

    for (auto& chip : layout.chips) {
        auto rect = placed(chip.rect);
        ink.fill(rect, colors.field);
        ink.frame(rect, chip.part == Part::Yes ? colors.accent : colors.line);
        int x = ink.text(chip.key, { rect.x() + 8, rect.y(), rect.width() - 8, rect.height() }, Type::Tab, colors.dim);
        ink.text(chip.label, { x + 8, rect.y(), rect.maxX() - x - 8, rect.height() }, Type::OpenTab, colors.ink);
    }
}

String Sheet::state() const
{
    if (!m_shownAt)
        return { };
    StringBuilder words;
    auto& layout = layoutFor(m_width, m_height);
    words.append(layout.who, layout.nameCut ? " (cut)"_s : ""_s, '|');
    bool isFirst = true;
    for (auto& line : layout.lines) {
        if (!std::exchange(isFirst, false))
            words.append('/');
        words.append(line);
    }
    words.append('|', m_question.warning, layout.warningCut ? " (cut)"_s : ""_s, '|');
    for (size_t i = 0; i < m_edits.size(); ++i) {
        if (i)
            words.append(',');
        if (m_question.fields[i].isSecret)
            words.append(m_edits[i].text().length());
        else
            words.append(m_edits[i].text());
    }
    words.append('|', m_edits.isEmpty() ? 0 : m_field + 1, '|');
    for (auto& chip : layout.chips)
        words.append(chip.part == Part::Yes ? ""_s : "/"_s, chip.label, chip.rect.maxY() < m_height && chip.rect.maxX() < m_width ? ""_s : " (out of sight)"_s);
    if (m_question.files) {
        auto& offers = m_question.files->offers();
        words.append('|');
        for (size_t i = 0; i < offers.size(); ++i)
            words.append(i ? ","_s : ""_s, i == m_offer ? ">"_s : ""_s, offers[i].name, offers[i].isDirectory ? "/"_s : ""_s);
        if (auto more = m_question.files->more())
            words.append(" +"_s, more);
    }
    return words.toString();
}

} // namespace Boosty
