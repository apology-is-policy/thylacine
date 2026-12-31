#include "config.h"
#include "Ink.h"

#include <WebCore/Color.h>
#include <WebCore/FontCascade.h>
#include <WebCore/FontCascadeDescription.h>
#include <WebCore/FontCascadeInlines.h>
#include <WebCore/GraphicsContextSkia.h>
#include <WebCore/StringTruncator.h>
#include <WebCore/TextRun.h>
#include <array>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkColorSpace.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkPaint.h>
#include <skia/core/SkPathBuilder.h>
#include <skia/core/SkPixmap.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/text/AtomString.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>

namespace Boosty {
using namespace WebCore;

static std::unique_ptr<SkCanvas> canvasOn(const Picture& picture)
{
    auto info = SkImageInfo::MakeN32Premul(picture.size.width(), picture.size.height(), SkColorSpace::MakeSRGB());
    return SkCanvas::MakeRasterDirect(info, picture.pixels, info.minRowBytes());
}

Ink::Ink(const Picture& picture, const IntRect& clip)
    : m_canvas(canvasOn(picture))
    , m_context(makeUnique<GraphicsContextSkia>(*m_canvas, RenderingMode::Unaccelerated, RenderingPurpose::Unspecified))
{
    m_canvas->clipIRect(SkIRect::MakeXYWH(clip.x(), clip.y(), clip.width(), clip.height()));
}

Ink::~Ink() = default;

const FontCascade& Ink::font(Type type)
{
    struct Style {
        float size;
        unsigned weight;
    };
    static constexpr std::array styles { Style { 12, 400 }, Style { 12, 500 }, Style { 13, 400 }, Style { 13, 500 }, Style { 14, 400 }, Style { 20, 500 } };
    static NeverDestroyed<std::array<std::unique_ptr<FontCascade>, styles.size()>> fonts;
    auto& font = fonts.get()[std::to_underlying(type)];
    if (!font) {
        auto style = styles[std::to_underlying(type)];
        FontCascadeDescription description;
        description.setFamilies(Vector<FontFamily> { { "IBM Plex Sans"_s, FontFamilyKind::Specified }, { "sans-serif"_s, FontFamilyKind::Generic } });
        description.setSpecifiedSize(style.size);
        description.setComputedSize(style.size);
        description.setWeight(FontSelectionValue { static_cast<int>(style.weight) });
        font = makeUnique<FontCascade>(WTF::move(description));
        font->update();
    }
    return *font;
}

void Ink::fill(const IntRect& rect, Color color)
{
    SkPaint paint;
    paint.setColor(color);
    m_canvas->drawIRect(SkIRect::MakeXYWH(rect.x(), rect.y(), rect.width(), rect.height()), paint);
}

void Ink::frame(const IntRect& rect, Color color)
{
    fill({ rect.x(), rect.y(), rect.width(), 1 }, color);
    fill({ rect.x(), rect.maxY() - 1, rect.width(), 1 }, color);
    fill({ rect.x(), rect.y(), 1, rect.height() }, color);
    fill({ rect.maxX() - 1, rect.y(), 1, rect.height() }, color);
}

void Ink::sign(Sign sign, const IntRect& box, Color color)
{
    SkPathBuilder path;
    auto lines = [&](std::initializer_list<SkPoint> points) {
        bool isFirst = true;
        for (auto point : points) {
            if (std::exchange(isFirst, false))
                path.moveTo(point);
            else
                path.lineTo(point);
        }
    };
    // On a square of 14.
    switch (sign) {
    case Sign::Back:
        lines({ { 9, 2 }, { 4, 7 }, { 9, 12 } });
        break;
    case Sign::Forward:
        lines({ { 5, 2 }, { 10, 7 }, { 5, 12 } });
        break;
    case Sign::Reload:
        path.arcTo(SkRect::MakeLTRB(2, 2, 12, 12), 0, 312, true);
        lines({ { 12, 1 }, { 12, 4 }, { 9, 4 } });
        break;
    case Sign::Stop:
        lines({ { 3, 3 }, { 11, 11 } });
        lines({ { 11, 3 }, { 3, 11 } });
        break;
    case Sign::Menu:
        lines({ { 2, 3.5 }, { 12, 3.5 } });
        lines({ { 2, 7 }, { 12, 7 } });
        lines({ { 2, 10.5 }, { 12, 10.5 } });
        break;
    case Sign::Plus:
        lines({ { 7, 2.5 }, { 7, 11.5 } });
        lines({ { 2.5, 7 }, { 11.5, 7 } });
        break;
    case Sign::Lock:
    case Sign::NoLock:
        lines({ { 3, 6.5 }, { 11, 6.5 }, { 11, 12 }, { 3, 12 }, { 3, 6.5 } });
        lines({ { 4.7, 6.5 }, { 4.7, 4.5 } });
        path.arcTo(SkRect::MakeLTRB(4.7, 2.2, 9.3, 6.8), 180, 180, false);
        if (sign == Sign::Lock)
            path.lineTo(9.3, 6.5);
        else
            lines({ { 1.5, 1.5 }, { 12.5, 13 } });
        break;
    }

    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setStyle(SkPaint::kStroke_Style);
    paint.setStrokeWidth(1.5);
    paint.setColor(color);
    m_canvas->save();
    m_canvas->translate(box.x() + (box.width() - 14) / 2., box.y() + (box.height() - 14) / 2.);
    m_canvas->drawPath(path.detach(), paint);
    m_canvas->restore();
}

int Ink::text(const String& text, const IntRect& box, Type type, Color color, Cut cut)
{
    if (text.isEmpty() || box.isEmpty())
        return box.x();
    auto& font = Ink::font(type);
    float width = 0;
    auto shown = cut == Cut::End ? StringTruncator::rightTruncate(text, box.width(), font, width) : StringTruncator::leftTruncate(text, box.width(), font, width);
    draw(shown, box, box.x(), type, color);
    return std::min<int>(box.x() + std::ceil(width), box.maxX());
}

void Ink::draw(const String& text, const IntRect& box, int x, Type type, Color color)
{
    auto& font = Ink::font(type);
    auto& metrics = font.metricsOfPrimaryFont();
    int baseline = box.y() + (box.height() - metrics.intHeight()) / 2 + metrics.intAscent();
    m_context->setFillColor(SRGBA<uint8_t> { static_cast<uint8_t>(color >> 16), static_cast<uint8_t>(color >> 8), static_cast<uint8_t>(color) });
    m_canvas->save();
    m_canvas->clipIRect(SkIRect::MakeXYWH(box.x(), box.y(), box.width(), box.height()));
    m_context->drawBidiText(font, TextRun { text }, FloatPoint(x, baseline));
    m_canvas->restore();
}

void Ink::line(const String& text, const IntRect& box, int scrolled, Type type, Color color)
{
    if (!text.isEmpty())
        draw(text, box, box.x() - scrolled, type, color);
}

String Ink::shortenedInMiddle(const String& word, Type type, int width)
{
    return StringTruncator::centerTruncate(word, width, font(type));
}

Vector<String> Ink::linesOf(const String& text, Type type, int width, size_t limit)
{
    Vector<String> lines;
    if (!limit || text.isEmpty())
        return lines;
    StringBuilder line;
    float used = 0;
    float space = Ink::width(String { " "_s }, type);
    for (auto word : StringView { text }.split(' ')) {
        float length = Ink::width(word, type);
        if (!line.isEmpty() && used + space + length > width) {
            lines.append(line.toString());
            if (lines.size() == limit)
                return lines;
            line.clear();
            used = 0;
        }
        if (!line.isEmpty()) {
            line.append(' ');
            used += space;
        }
        line.append(word);
        used += length;
    }
    if (!line.isEmpty())
        lines.append(line.toString());
    return lines;
}

void Ink::points(std::span<const uint32_t> points, const IntSize& size, const IntPoint& at)
{
    auto info = SkImageInfo::MakeN32Premul(size.width(), size.height());
    if (size.isEmpty() || points.size_bytes() < info.computeMinByteSize())
        return;
    if (auto image = SkImages::RasterFromPixmap({ info, points.data(), info.minRowBytes() }, nullptr, nullptr))
        m_canvas->drawImage(image, at.x(), at.y());
}

float Ink::width(StringView text, Type type)
{
    return text.isEmpty() ? 0 : font(type).width(TextRun { text });
}

unsigned Ink::offsetAt(const String& text, Type type, float x)
{
    if (text.isEmpty() || x <= 0)
        return 0;
    return font(type).offsetForPosition(TextRun { text }, x, true);
}

} // namespace Boosty
