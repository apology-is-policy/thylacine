// A list to choose from, over the page: what a page's <select> offers, or what the browser can do at a place.
#pragma once

#include "Colors.h"
#include "Screen.h"
#include <wtf/CompletionHandler.h>
#include <wtf/MonotonicTime.h>
#include <wtf/Vector.h>
#include <wtf/text/WTFString.h>

namespace Boosty {

class Ink;

struct MenuItem {
    String label { };
    bool isEnabled { true };
    bool isHeading { false }; // of the items below it
    bool isSeparator { false };
    bool isInGroup { false }; // below a heading

    bool canBeChosen() const { return isEnabled && !isHeading && !isSeparator; }
};

class Menu {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Menu);
public:
    // -1 for none.
    using Answer = CompletionHandler<void(int)>;

    // It opens below the anchor, or above it where more room is.
    Menu(Vector<MenuItem>&&, int chosen, const IntRect& anchor, Seconds pause, Answer&&);
    // Hands the answer on. What comes of it may reach the window again: it has let go of the list by then.
    ~Menu();

    enum class Did : uint8_t { Nothing, Changed, Closed };
    Did handleKey(const Event&);
    // Points are the window's.
    Did handleMove(const IntPoint&);
    void openedBy(Event::Button, const IntPoint&);
    void handlePress(const Event&);
    Did handleRelease(const Event&);
    Did handleWheel(int notches);

    // Where it stands. It never leaves its room.
    IntRect placeIn(const IntRect& room);
    IntRect rect() const { return m_rect; }
    void paint(Ink&, const Colors&);
    void wasShown();

    // For a test, empty before the user has seen it: "the first line shown|the lit item, from 1|the items, a slash between two, at most 20 of them": a
    // heading ends in a colon, one that cannot be chosen stands in brackets.
    String state() const;

private:
    static constexpr int rowHeight = 24, side = 10;

    size_t rows() const { return std::max((m_rect.height() - 2) / rowHeight, 1); }
    std::optional<size_t> itemAt(const IntPoint&) const;
    Did light(int);
    Did step(int from, int by);
    bool ready(MonotonicTime) const;
    Did choose(int, MonotonicTime);
    Did type(char32_t);
    Did scrollTo(int first);

    Vector<MenuItem> m_items;
    Answer m_answer;
    IntRect m_anchor;
    IntRect m_rect;
    int m_first { 0 };
    int m_lit { -1 };
    int m_chosen { -1 };
    int m_result { -1 };
    int m_width { 0 };
    std::optional<IntPoint> m_pointer;
    const Seconds m_pause;
    Event::Button m_button { Event::Button::None };
    std::optional<IntPoint> m_openingPress;
    std::optional<MonotonicTime> m_shownAt;
    String m_typed;
    MonotonicTime m_typedAt;
};

} // namespace Boosty
