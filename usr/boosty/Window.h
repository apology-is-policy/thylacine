// The browser's window: a line of tabs, the address line, and the page of the open tab below them. Whatever the browser itself has to say stands in or
// hangs from these two lines, where no page can paint.
#pragma once

#include "Colors.h"
#include "LineEdit.h"
#include "Screen.h"
#include "Tab.h"
#include <WebCore/Region.h>
#include <wtf/HashSet.h>
#include <wtf/MonotonicTime.h>

namespace Boosty {

class Ink;

class Window final : private ScreenClient, private TabClient {
    WTF_MAKE_NONCOPYABLE(Window);
public:
    // The configuration is the one of every page that the user opens.
    Window(WKPageConfigurationRef, const Colors&);
    ~Window();

    bool open();
    void openTab(const WTF::URL&);
    void openTabForWords(const String&);

private:
    static constexpr int tabLine = 28;
    static constexpr int addressLine = 34;
    static constexpr int pageTop = tabLine + addressLine;
    static constexpr int noticeHeight = 27;
    // Every page takes a process, and the engine ends the browser when it cannot make one more thing that it needs.
    static constexpr size_t mostTabs = 24;

    enum class Place : uint8_t { Nowhere, Tab, NewTab, Back, Forward, Reload, Field, Notice, Page };
    struct Hit {
        Place place { Place::Nowhere };
        size_t tab { 0 };
    };

    // ScreenClient
    void handle(const Event&) final;
    void pictureIsHere(Picture, bool isNew) final;
    void closeWasAsked() final;
    void screenIsGone() final;
    State state() const final;

    // TabClient
    void tabChanged(Tab&) final;
    void tabNeedsDisplay(Tab&, const IntRect&) final;
    Tab* openTabFor(Tab& opener, WKPageConfigurationRef) final;
    void openBehind(Tab& opener, const WTF::URL&) final;
    void tabAsksToClose(Tab&) final;
    void tell(Tab&, const String&) final;

    Tab* current() const { return m_current < m_tabs.size() ? m_tabs[m_current].get() : nullptr; }
    Tab* addTab(size_t at, WKPageConfigurationRef, Tab::Kind);
    void openEmptyTab();
    void showTab(size_t);
    void closeTab(size_t);
    void updateStates();
    void updateTitle();

    IntRect tabRect(size_t) const;
    IntRect newTabRect() const;
    IntRect fieldRect() const;
    IntRect fieldTextRect() const;
    IntRect noticeRect() const;
    IntRect pageRect() const;
    Hit hitTest(IntPoint) const;

    void handleKey(const Event&);
    bool handleShortcut(const Event&);
    void handleFieldKey(const Event&);
    void handleButton(const Event&);
    void sendMouse(const Event&, int type);
    void sendWheel(const Event&);

    void beginEditing();
    void endEditing();
    void go();
    void setNotice(const String&);
    void keepCaretInField();

    void damage(const IntRect&);
    void damageLines() { damage({ 0, 0, m_size.width(), pageTop }); }
    void schedulePaint();
    void paint();
    void paintTabs(Ink&);
    void paintAddress(Ink&);
    void paintEdit(Ink&, const IntRect&);
    void paintNotice(Ink&);
    void paintPage(const IntRect&);

    WKRetainPtr<WKPageConfigurationRef> m_configuration;
    Colors m_colors;
    std::unique_ptr<Screen> m_screen;
    Vector<std::unique_ptr<Tab>> m_tabs;
    size_t m_current { 0 };
    String m_title;
    String m_notice;

    Picture m_picture;
    IntSize m_size;
    WebCore::Region m_damage;
    bool m_isPaintScheduled { false };

    LineEdit m_edit;
    bool m_isEditing { false };
    int m_fieldScroll { 0 };
    bool m_isActive { true };

    // What the user holds down belongs to the one that was told of it first.
    Place m_pressed { Place::Nowhere };
    Event::Button m_pressedButton { Event::Button::None };
    HashSet<unsigned, WTF::IntHash<unsigned>, WTF::UnsignedWithZeroKeyHashTraits<unsigned>> m_ownKeys;
    IntPoint m_clickPosition;
    MonotonicTime m_clickTime;
    Event::Button m_clickButton { Event::Button::None };
    int m_clicks { 0 };
};

} // namespace Boosty
