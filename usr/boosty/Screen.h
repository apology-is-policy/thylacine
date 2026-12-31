// Where the window is seen: a tile of Halcyon on Thylacine (TileScreen.cpp), paper in a test on another system (PaperScreen.cpp). One of the two is
// linked. Everything here is called on the main thread, and calls back there.
#pragma once

#include <WebCore/IntRect.h>
#include <memory>
#include <wtf/MonotonicTime.h>
#include <wtf/Vector.h>
#include <wtf/text/WTFString.h>

struct WKPageMemoryCount;

namespace Boosty {

using WebCore::IntPoint;
using WebCore::IntRect;
using WebCore::IntSize;

class Clipboard;

struct Modifier {
    static constexpr unsigned Shift = 1, Control = 2, Alt = 4, Super = 8;
};

struct Event {
    // AllUp: whatever was held down is up, and no single event will say so.
    enum class Kind : uint8_t { Key, PointerMove, PointerButton, Wheel, Focus, AllUp };
    enum class Button : uint8_t { None, Left, Middle, Right, Back, Forward };

    // TileScreen stamps the batch on the reader thread. Paper events begin here.
    MonotonicTime when { MonotonicTime::now() };
    Kind kind { Kind::Key };
    unsigned modifiers { 0 };
    bool isDown { false }; // a key or a button; for Focus: the keys come here from now on
    bool isRepeat { false };
    uint16_t place { 0 }; // of a key: evdev's number
    char32_t character { 0 }; // what the user's layout makes of it, 0 for nothing and when it goes up
    Button button { Button::None };
    IntPoint position;
    int notches { 0 }; // of the wheel, away from the user positive
    // Of a key that pastes, once the clipboard has been asked for it (Window::paste): null before that, and empty when it had none.
    String text;
    bool isLastCopyOfPage { false }; // a page of this browser made it, and nobody has copied anything since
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

    // For a screen that is a test: how many tabs there are, the process of the open tab's page, and what the window said last. The address line is
    // "BEFORE|SITE|AFTER|none, lock or open|here or asked", and while the user writes in it "editing|TEXT|start or cut". awaitsPicture: another page has come,
    // and it is not seen yet.
    struct State {
        size_t tabs { 0 };
        int pageProcess { 0 };
        String line;
        String notice;
        String trouble;
        String reason;
        bool isLoading { false };
        bool awaitsPicture { false };
        // How often the load that the user asked for last was ended by others and begun again.
        unsigned timesLost { 0 };
        size_t asleep { 0 };
        String question;
        String list;
        String finder;
        String files;
        String drag;
        bool isQuestionReady { false };
    };
    virtual State state() const = 0;

    // Only the paper screen asks. A display test without a browser has no sample.
    virtual void countForTesting(uint64_t&, bool&, WKPageMemoryCount&) const { }
};

class Screen {
public:
    // Null when there is none; why goes to the terminal that the program was started from.
    static std::unique_ptr<Screen> open(ScreenClient&);
    virtual ~Screen() = default;

    // Hands the picture over with the parts of it that changed. pictureIsHere() gives it back.
    virtual void show(const Vector<IntRect>& changed) = 0;
    virtual void setTitle(const String&) = 0;
    virtual Clipboard& clipboard() = 0;
};

} // namespace Boosty
