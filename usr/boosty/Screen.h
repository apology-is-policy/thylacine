// Where the window is seen: a tile of Halcyon on Thylacine (TileScreen.cpp), paper in a test on another system (PaperScreen.cpp). One of the two is
// linked. Everything here is called on the main thread, and calls back there.
#pragma once

#include <WebCore/IntRect.h>
#include <memory>
#include <wtf/Vector.h>
#include <wtf/text/WTFString.h>

namespace Boosty {

using WebCore::IntPoint;
using WebCore::IntRect;
using WebCore::IntSize;

struct Modifier {
    static constexpr unsigned Shift = 1, Control = 2, Alt = 4, Super = 8;
};

struct Event {
    enum class Kind : uint8_t { Key, PointerMove, PointerButton, Wheel, Focus };
    enum class Button : uint8_t { None, Left, Middle, Right, Back, Forward };

    Kind kind { Kind::Key };
    unsigned modifiers { 0 };
    bool isDown { false }; // a key or a button; for Focus: the keys come here from now on
    bool isRepeat { false };
    uint16_t place { 0 }; // of a key: evdev's number
    char32_t character { 0 }; // what the user's layout makes of it, 0 for nothing
    Button button { Button::None };
    IntPoint position;
    int notches { 0 }; // of the wheel, away from the user positive
};

// Rows of 0xAARRGGBB without gaps.
struct Picture {
    uint32_t* pixels { nullptr };
    IntSize size;

    bool isEmpty() const { return !pixels || size.isEmpty(); }
};

class ScreenClient {
public:
    virtual ~ScreenClient() = default;

    virtual void handle(const Event&) = 0;
    // The picture may be painted until it is shown. A new one has another size or has lost what was on it.
    virtual void pictureIsHere(Picture, bool isNew) = 0;
    virtual void closeWasAsked() = 0;
    virtual void screenIsGone() = 0;

    // For a screen that is a test: how many tabs there are, and the process of the open tab's page.
    struct State {
        size_t tabs { 0 };
        int pageProcess { 0 };
    };
    virtual State state() const = 0;
};

class Screen {
public:
    // Null when there is none; why goes to the terminal that the program was started from.
    static std::unique_ptr<Screen> open(ScreenClient&);
    virtual ~Screen() = default;

    // Hands the picture over with the parts of it that changed. pictureIsHere() gives it back.
    virtual void show(const Vector<IntRect>& changed) = 0;
    virtual void setTitle(const String&) = 0;
};

} // namespace Boosty
