// Places on the keyboard, and what a line of text does with them.
#pragma once

#include "LineEdit.h"
#include "Screen.h"

namespace Boosty {

// evdev's numbers.
enum Key : uint16_t {
    Escape = 1, Digit1 = 2, Digit8 = 9, Digit9 = 10, Digit0 = 11, Minus = 12, Equal = 13, Backspace = 14, TabKey = 15, Enter = 28,
    F3 = 61, F5 = 63, F6 = 64, KeypadMinus = 74, KeypadPlus = 78, KeypadEnter = 96, Home = 102, Up = 103, Up = 103, PageUp = 104, Left = 105, Right = 106, End = 107, Down = 108, Down = 108, PageDown = 109, Delete = 111
};

// The letter on a key that is pressed with Control, which most layouts turn into a control character.
inline char16_t letterOf(const Event& event)
{
    if (event.character && event.character <= 26)
        return 'a' + event.character - 1;
    return event.character < 0x80 ? toASCIILower(static_cast<char16_t>(event.character)) : 0;
}

// Whether the key was one for a line of text.
bool write(LineEdit&, const Event&);

} // namespace Boosty
