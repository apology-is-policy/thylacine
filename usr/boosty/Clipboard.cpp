#include "config.h"
#include "Clipboard.h"

#include <utility>
#include <wtf/RunLoop.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/text/StringView.h>

namespace Boosty {

String Clipboard::clean(const String& text)
{
    StringBuilder kept;
    char32_t before = 0;
    for (auto character : StringView { text }.codePoints()) {
        bool isEndOfLine = character == '\r' || (character == '\n' && before != '\r');
        before = character;
        if (isEndOfLine)
            kept.append('\n');
        else if (character == '\t' || (character >= 0x20 && !(character >= 0x7F && character < 0xA0) && !U_IS_SURROGATE(character)))
            kept.append(character);
    }
    return kept.toString();
}

void Clipboard::copy(const String& text, Copied&& copied)
{
    auto cleaned = clean(text);
    // Nothing of it is text, and what was copied before stays.
    if (cleaned.isEmpty() && !text.isEmpty()) {
        RunLoop::mainSingleton().dispatch([copied = WTF::move(copied)] {
            copied(Trouble::Refused, 0);
        });
        return;
    }
    if (cleaned.utf8().length() > most) {
        RunLoop::mainSingleton().dispatch([copied = WTF::move(copied)] {
            copied(Trouble::TooLong, 0);
        });
        return;
    }
    put(WTF::move(cleaned), WTF::move(copied));
}

void OwnClipboard::put(String&& text, Copied&& copied)
{
    m_text = WTF::move(text);
    RunLoop::mainSingleton().dispatch([copied = WTF::move(copied), which = ++m_which] {
        copied(Trouble::None, which);
    });
}

void OwnClipboard::paste(Pasted&& pasted)
{
    RunLoop::mainSingleton().dispatch([pasted = WTF::move(pasted), content = Content { m_text, m_which }]() mutable {
        pasted(WTF::move(content));
    });
}

} // namespace Boosty
