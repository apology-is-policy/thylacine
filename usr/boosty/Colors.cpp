#include "config.h"
#include "Colors.h"

#include <wtf/ASCIICType.h>

namespace Boosty {

static Color between(Color from, Color to, unsigned parts, unsigned of)
{
    Color result = 0xFF;
    for (int shift = 16; shift >= 0; shift -= 8) {
        unsigned a = from >> shift & 0xFF, b = to >> shift & 0xFF;
        result = result << 8 | (a * (of - parts) + b * parts + of / 2) / of;
    }
    return result;
}

Colors Colors::from(std::string_view palette)
{
    Colors colors;
    bool isChanged = false;
    while (!palette.empty()) {
        auto end = palette.find('\n');
        auto line = palette.substr(0, end);
        palette.remove_prefix(end == std::string_view::npos ? palette.size() : end + 1);

        auto equals = line.find('=');
        if (equals == std::string_view::npos || line.size() != equals + 7)
            continue;
        Color color = 0xFF;
        bool isColor = true;
        for (auto character : line.substr(equals + 1)) {
            isColor &= isASCIIHexDigit(character);
            color = color << 4 | (isASCIIHexDigit(character) ? toASCIIHexValue(character) : 0);
        }
        if (!isColor)
            continue;

        auto role = line.substr(0, equals);
        Color* place = role == "bg" ? &colors.ground
            : role == "surface" ? &colors.lifted
            : role == "border" ? &colors.line
            : role == "fg" ? &colors.ink
            : role == "dim" ? &colors.dim
            : role == "accent" ? &colors.accent
            : role == "moss" ? &colors.secure
            : role == "cinnabar" ? &colors.warning
            : nullptr;
        if (!place)
            continue;
        *place = color;
        isChanged = true;
    }
    if (isChanged) {
        colors.field = between(colors.ground, colors.line, 1, 4);
        colors.quiet = between(colors.dim, colors.ink, 1, 2);
        colors.off = between(colors.dim, colors.ground, 1, 2);
        colors.selection = between(colors.field, colors.accent, 3, 10);
    }
    return colors;
}

} // namespace Boosty
