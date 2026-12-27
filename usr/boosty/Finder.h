// Looks for words in the page in front. The words are the user's. The page gets them, and answers with two numbers and no more.
#pragma once

#include "Colors.h"
#include "Ink.h"
#include "LineEdit.h"
#include "Screen.h"
#include <wtf/Function.h>

namespace Boosty {

class Finder {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Finder);
public:
    // With empty words: what the page shows of the last ones is to go.
    using Look = Function<void(const String& words, bool isBackwards)>;

    // The words that were looked for last stand there, and no page is asked for them before the user says so.
    Finder(const String& words, Look&&);

    // How many places are counted.
    static constexpr unsigned most = 1000;

    enum class Did : uint8_t { Nothing, Changed, Closed };
    Did handleKey(const Event&);
    // Points are the window's.
    Did handlePress(const IntPoint&, bool extends);
    Did goOn(bool isBackwards);
    Did wasFound(const String& words, unsigned count, int index);

    const String& words() const { return m_edit.text(); }
    const LineEdit& edit() const { return m_edit; }
    bool hasKeys() const { return m_hasKeys; }
    void takeKeys();
    void leaveKeys() { m_hasKeys = false; }

    // At the right, where it covers the least of a page.
    IntRect placeIn(const IntRect& room);
    void paint(Ink&, const Colors&, bool isActive);

    // For a test, as it was painted: "the words|what was found|keys", the last only while it gets them.
    const String& state() const { return m_painted; }

private:
    static constexpr int widest = 440, side = 6, signs = 3, signWidth = 26, foundWidth = 128;

    IntRect signRect(int) const;
    IntRect fieldRect() const;
    IntRect textRect() const;
    int scrolled() const;

    LineEdit m_edit;
    Look m_look;
    String m_found { emptyString() };
    String m_painted { emptyString() };
    IntRect m_rect;
    bool m_hasKeys { true };
};

} // namespace Boosty
