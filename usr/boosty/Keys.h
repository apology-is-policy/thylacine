// Places on the keyboard, and what a line of text does with them.
#pragma once

#include "LineEdit.h"
#include "Screen.h"

namespace Boosty {

// evdev's numbers.
enum Key : uint16_t {
    Escape = 1, Digit1 = 2, Digit8 = 9, Digit9 = 10, Digit0 = 11, Minus = 12, Equal = 13, Backspace = 14, TabKey = 15, Enter = 28,
    LeftControl = 29, LeftShift = 42, RightShift = 54, LeftAlt = 56, RightControl = 97, RightAlt = 100, LeftSuper = 125, RightSuper = 126,
    F1 = 59, F3 = 61, F5 = 63, F6 = 64, F10 = 68, KeypadMinus = 74, KeypadPlus = 78, F11 = 87, F12 = 88,
    F13 = 183, F24 = 194, KeypadEnter = 96, Home = 102, Up = 103, PageUp = 104, Left = 105, Right = 106, End = 107, Down = 108, PageDown = 109, Insert = 110, Delete = 111
};

// The letter on a key that is pressed with Control, which most layouts turn into a control character.
inline char16_t letterOf(const Event& event)
{
    if (event.character && event.character <= 26)
        return 'a' + event.character - 1;
    return event.character < 0x80 ? toASCIILower(static_cast<char16_t>(event.character)) : 0;
}

inline bool isCopy(const Event& event)
{
    return event.modifiers == Modifier::Control && (event.place == Insert || letterOf(event) == 'c');
}

inline bool isCut(const Event& event)
{
    return (event.modifiers == Modifier::Shift && event.place == Delete) || (event.modifiers == Modifier::Control && letterOf(event) == 'x');
}

// With Shift a page takes the words alone.
inline bool isPaste(const Event& event)
{
    return (event.modifiers == Modifier::Shift && event.place == Insert) || ((event.modifiers & ~Modifier::Shift) == Modifier::Control && letterOf(event) == 'v');
}

// A key that only changes what others do.
inline bool isModifier(const Event& event)
{
    switch (event.place) {
    case LeftControl:
    case RightControl:
    case LeftShift:
    case RightShift:
    case LeftAlt:
    case RightAlt:
    case LeftSuper:
    case RightSuper:
        return true;
    }
    return false;
}

// A page can change a control without producing text. Spare the tab
// unless this was movement, scrolling, a modifier or a read-only command.
inline bool mayEditPage(const Event& event)
{
    if (isModifier(event) || isCopy(event) || (event.modifiers == Modifier::Control && letterOf(event) == 'a'))
        return false;
    auto place = event.place;
    if ((place >= F1 && place <= F10) || (place >= F11 && place <= F12) || (place >= F13 && place <= F24))
        return false;
    return place != PageUp && place != PageDown && place != Home && place != End && place != Left && place != Right && place != Escape;
}

// Whether the key was one for a line of text.
bool write(LineEdit&, const Event&);

} // namespace Boosty
