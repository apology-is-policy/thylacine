// Boxes, signs and text on a picture. Text is laid out by the engine, so a page's title is right in every script that a page is.
#pragma once

#include "Colors.h"
#include "Screen.h"
#include <memory>

class SkCanvas;

namespace WebCore {
class FontCascade;
class GraphicsContextSkia;
}

namespace Boosty {

enum class Type : uint8_t { Tab, OpenTab, Address, Site, Words, Heading };

class Ink {
public:
    // Paints inside of clip only.
    Ink(const Picture&, const IntRect& clip);
    ~Ink();

    enum class Sign : uint8_t { Back, Forward, Reload, Stop, Menu, Plus, Lock, NoLock };
    enum class Cut : uint8_t { End, Start }; // of a text that is too long

    void fill(const IntRect&, Color);
    void frame(const IntRect&, Color);
    void sign(Sign, const IntRect&, Color);
    // In the middle of the box's height. Returns where the text ends.
    int text(const String&, const IntRect&, Type, Color, Cut = Cut::End);

    // One line that may be longer than the box, of which `scrolled` pixels have gone out at the left.
    void line(const String&, const IntRect&, int scrolled, Type, Color);

    // Rows of premultiplied points without gaps, with their first one at a place of the picture.
    void points(std::span<const uint32_t>, const IntSize&, const IntPoint&);

    static float width(StringView, Type);
    static String shortenedInMiddle(const String&, Type, int width);
    static Vector<String> linesOf(const String&, Type, int width, size_t limit = notFound);
    // The place in the text that is nearest to a point.
    static unsigned offsetAt(const String&, Type, float x);

private:
    static const WebCore::FontCascade& font(Type);
    void draw(const String&, const IntRect&, int x, Type, Color);

    std::unique_ptr<SkCanvas> m_canvas;
    std::unique_ptr<WebCore::GraphicsContextSkia> m_context;
};

} // namespace Boosty
