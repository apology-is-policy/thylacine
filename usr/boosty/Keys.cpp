#include "config.h"
#include "Keys.h"

namespace Boosty {

bool write(LineEdit& edit, const Event& event)
{
    if (!event.text.isNull()) {
        edit.insert(event.text);
        return true;
    }
    using Unit = LineEdit::Unit;
    bool withShift = event.modifiers & Modifier::Shift;
    auto unit = event.modifiers & Modifier::Control ? Unit::Word : Unit::Character;
    switch (event.place) {
    case Backspace:
    case Delete:
        edit.erase(unit, event.place == Delete);
        return true;
    case Left:
    case Right:
        edit.move(unit, event.place == Right, withShift);
        return true;
    case Home:
    case End:
        edit.move(Unit::Line, event.place == End, withShift);
        return true;
    default:
        if (event.modifiers == Modifier::Control && letterOf(event) == 'a') {
            edit.selectAll();
            return true;
        }
        if ((event.modifiers & (Modifier::Control | Modifier::Alt | Modifier::Super)) || event.character < 0x20 || event.character == 0x7F)
            return false;
        edit.insert(String::fromCodePoint(event.character));
        return true;
    }
}

} // namespace Boosty
