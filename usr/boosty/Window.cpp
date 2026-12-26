#include "config.h"
#include "Window.h"

#include "Address.h"
#include "Ink.h"
#include <WebKit/WKEvent.h>
#include <WebKit/WKEventPlayStation.h>
#include <WebKit/WKPagePrivate.h>
#include <WebKit/WKPagePrivatePlayStation.h>
#include <WebKit/WKPagePrivateThylacine.h>
#include <WebKit/WKRunLoop.h>
#include <stdio.h>
#include <unicode/uchar.h>
#include <wtf/RunLoop.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>

namespace Boosty {
using Button = Event::Button;

// Places on the keyboard, evdev's numbers.
enum Key : uint16_t {
    Escape = 1, Digit1 = 2, Digit8 = 9, Digit9 = 10, Digit0 = 11, Minus = 12, Equal = 13, Backspace = 14, TabKey = 15, Enter = 28,
    F5 = 63, F6 = 64, KeypadMinus = 74, KeypadPlus = 78, KeypadEnter = 96, Home = 102, PageUp = 104, Left = 105, Right = 106, End = 107, PageDown = 109, Delete = 111
};

// The letter on a key that is pressed with Control, which most layouts turn into a control character.
static char16_t letterOf(const Event& event)
{
    if (event.character && event.character <= 26)
        return 'a' + event.character - 1;
    return event.character < 0x80 ? toASCIILower(static_cast<char16_t>(event.character)) : 0;
}

// What a page calls itself, for one line of the browser's: nothing in it breaks the line or turns the text around it.
static String oneLine(const String& text)
{
    StringBuilder result;
    for (auto character : StringView { text }.codePoints()) {
        auto type = u_charType(character);
        if (type == U_CONTROL_CHAR || type == U_LINE_SEPARATOR || type == U_PARAGRAPH_SEPARATOR)
            result.append(' ');
        else if (!u_hasBinaryProperty(character, UCHAR_BIDI_CONTROL) && type != U_SURROGATE)
            result.append(character);
    }
    return result.toString().trim(isUnicodeCompatibleASCIIWhitespace<char16_t>);
}

// The sign says how the page came that is there. While another one is asked for, the old one is still seen below the new address.
static ShownAddress addressOf(const Tab& tab)
{
    auto address = shownAddress(tab.address());
    if (tab.isAwaited())
        address.mark = ShownAddress::Mark::None;
    return address;
}

static String nameOf(const Tab& tab)
{
    if (auto title = oneLine(tab.title()); !title.isEmpty())
        return title;
    auto address = shownAddress(tab.address());
    return address.site.isEmpty() ? "New page"_s : address.site;
}

Window::Window(WKPageConfigurationRef configuration, const Colors& colors)
    : m_configuration(configuration)
    , m_colors(colors)
{
}

Window::~Window() = default;

bool Window::open()
{
    m_screen = Screen::open(*this);
    if (m_screen && m_tabs.isEmpty())
        openEmptyTab();
    return !!m_screen;
}

// Tabs.

Tab* Window::addTab(size_t at, WKPageConfigurationRef configuration, Tab::Kind kind)
{
    if (m_tabs.size() >= mostTabs) {
        setNotice(makeString(mostTabs, " pages are open, and more than that Boosty does not keep. Close one first."_s));
        return nullptr;
    }
    auto tab = makeUnique<Tab>(static_cast<TabClient&>(*this), configuration, kind);
    tab->setSize(pageRect().size());
    auto* result = tab.get();
    m_tabs.insert(at, WTF::move(tab));
    damageLines();
    return result;
}

void Window::openTab(const URL& url)
{
    if (auto* tab = addTab(m_tabs.size(), m_configuration.get(), Tab::Kind::Empty)) {
        tab->load(url);
        showTab(m_tabs.size() - 1);
    }
}

void Window::openTabForWords(const String& words)
{
    auto destination = destinationFor(words);
    if (destination.problem.isNull() && !destination.url.isEmpty())
        return openTab(destination.url);
    openEmptyTab();
    m_edit.setText(words);
    setNotice(destination.problem);
}

void Window::openEmptyTab()
{
    if (!addTab(m_tabs.size(), m_configuration.get(), Tab::Kind::Empty))
        return;
    showTab(m_tabs.size() - 1);
    beginEditing();
}

Tab* Window::openTabFor(Tab& opener, WKPageConfigurationRef configuration)
{
    auto at = m_tabs.findIf([&](auto& tab) { return tab.get() == &opener; });
    auto* tab = addTab(at == notFound ? m_tabs.size() : at + 1, configuration, Tab::Kind::Opened);
    // It comes to the front when the one that opened it is there. A page behind does not get to the front that way.
    if (tab && at == m_current)
        showTab(at + 1);
    else if (tab && at != notFound && at < m_current)
        ++m_current;
    return tab;
}

void Window::openBehind(Tab& opener, const URL& url)
{
    auto at = m_tabs.findIf([&](auto& tab) { return tab.get() == &opener; });
    if (at == notFound || url.isEmpty())
        return;
    if (auto* tab = addTab(at + 1, m_configuration.get(), Tab::Kind::Empty)) {
        if (at < m_current)
            ++m_current;
        tab->load(url);
        updateStates();
    }
}

void Window::showTab(size_t index)
{
    if (index >= m_tabs.size())
        return;
    endEditing();
    setNotice({ });
    m_current = index;
    updateStates();
    updateTitle();
    damage({ { }, m_size });
    if (!current()->hasPage() && !current()->isLoading())
        beginEditing();
}

void Window::closeTab(size_t index)
{
    if (index >= m_tabs.size())
        return;
    auto tab = std::exchange(m_tabs[index], nullptr);
    m_tabs.removeAt(index);
    if (m_tabs.isEmpty())
        return closeWasAsked();
    if (index < m_current || m_current == m_tabs.size())
        --m_current;
    showTab(m_current);
}

void Window::tabAsksToClose(Tab& tab)
{
    // The question comes from the tab's own page.
    RunLoop::mainSingleton().dispatch([this, asked = &tab] {
        closeTab(m_tabs.findIf([&](auto& tab) { return tab.get() == asked; }));
    });
}

void Window::updateStates()
{
    for (size_t i = 0; i < m_tabs.size(); ++i)
        m_tabs[i]->setState(i == m_current, m_isActive, !m_isEditing);
}

void Window::updateTitle()
{
    auto title = current() ? nameOf(*current()) : String { };
    if (m_screen && title != m_title) {
        m_title = title;
        m_screen->setTitle(title);
    }
}

void Window::tabChanged(Tab& tab)
{
    damageLines();
    if (&tab == current())
        updateTitle();
}

void Window::tabNeedsDisplay(Tab& tab, const IntRect& rect)
{
    if (&tab != current())
        return;
    auto shown = rect;
    shown.move(0, pageTop);
    shown.intersect(pageRect());
    damage(shown);
}

void Window::tell(Tab& tab, const String& words)
{
    if (&tab == current())
        setNotice(words);
}

// Places.

IntRect Window::tabRect(size_t index) const
{
    static constexpr int widest = 240;
    int count = std::max<size_t>(m_tabs.size(), 1);
    int all = std::min(std::max(m_size.width() - newTabRect().width(), 0), count * widest);
    int left = all * static_cast<int>(index) / count;
    return { left, 0, all * (static_cast<int>(index) + 1) / count - left, tabLine - 1 };
}

IntRect Window::newTabRect() const
{
    static constexpr int width = 30;
    static constexpr int widest = 240;
    int left = std::min(std::max(m_size.width() - width, 0), static_cast<int>(m_tabs.size()) * widest);
    return { left, 0, width, tabLine - 1 };
}

static IntRect signRect(int number)
{
    return { 8 + number * 30, 28 + 3, 26, 26 };
}

IntRect Window::fieldRect() const
{
    int left = signRect(3).x() + 2;
    return { left, tabLine + 4, std::max(m_size.width() - left - 14, 0), 24 };
}

IntRect Window::fieldTextRect() const
{
    auto rect = fieldRect();
    bool hasSign = !m_isEditing && current() && addressOf(*current()).mark != ShownAddress::Mark::None;
    int before = hasSign ? 30 : 10;
    return { rect.x() + before, rect.y() + 1, std::max(rect.width() - before - 10, 0), rect.height() - 2 };
}

IntRect Window::noticeRect() const
{
    return m_notice.isEmpty() ? IntRect { } : IntRect { 0, pageTop, m_size.width(), std::min(noticeHeight, std::max(m_size.height() - pageTop, 0)) };
}

IntRect Window::pageRect() const
{
    return { 0, pageTop, m_size.width(), std::max(m_size.height() - pageTop, 0) };
}

Window::Hit Window::hitTest(IntPoint point) const
{
    if (point.y() < tabLine) {
        for (size_t i = 0; i < m_tabs.size(); ++i) {
            if (tabRect(i).contains(point))
                return { Place::Tab, i };
        }
        return { newTabRect().contains(point) ? Place::NewTab : Place::Nowhere };
    }
    if (point.y() < pageTop) {
        static constexpr Place places[] = { Place::Back, Place::Forward, Place::Reload };
        for (int i = 0; i < 3; ++i) {
            if (signRect(i).contains(point))
                return { places[i] };
        }
        return { fieldRect().contains(point) ? Place::Field : Place::Nowhere };
    }
    if (noticeRect().contains(point))
        return { Place::Notice };
    return { Place::Page };
}

// What the user does.

void Window::handle(const Event& event)
{
    switch (event.kind) {
    case Event::Kind::Key:
        return handleKey(event);
    case Event::Kind::PointerButton:
        return handleButton(event);
    case Event::Kind::Wheel:
        if (hitTest(event.position).place == Place::Page)
            sendWheel(event);
        return;
    case Event::Kind::PointerMove:
        if (m_pressed == Place::Field) {
            auto text = fieldTextRect();
            m_edit.place(Ink::offsetAt(m_edit.text(), Type::Address, event.position.x() - text.x() + m_fieldScroll), true);
            keepCaretInField();
            damage(fieldRect());
        } else if (m_pressed == Place::Page || (m_pressed == Place::Nowhere && hitTest(event.position).place == Place::Page))
            sendMouse(event, kWKEventMouseMove);
        return;
    case Event::Kind::Focus:
        m_isActive = event.isDown;
        // What was held down goes up somewhere else.
        m_ownKeys.clear();
        updateStates();
        damageLines();
        return;
    }
}

void Window::handleKey(const Event& event)
{
    if (!event.isDown) {
        if (!m_ownKeys.remove(event.place) && !m_isEditing && current())
            WKPageHandleKey(current()->page(), event.place, event.character, event.modifiers, false, false);
        return;
    }
    // Its going up is nothing to a page that did not see it go down, though the field may be left by then.
    m_ownKeys.add(event.place);
    if (handleShortcut(event))
        return;
    if (m_isEditing)
        return handleFieldKey(event);
    m_ownKeys.remove(event.place);
    if (!m_notice.isEmpty())
        setNotice({ });
    if (current())
        WKPageHandleKey(current()->page(), event.place, event.character, event.modifiers, true, event.isRepeat);
}

// The browser's own keys are taken before a page sees them, so no page can keep its user.
bool Window::handleShortcut(const Event& event)
{
    auto* tab = current();
    if (!tab)
        return false;
    bool withShift = event.modifiers & Modifier::Shift;
    switch (event.modifiers & (Modifier::Control | Modifier::Alt | Modifier::Super)) {
    case Modifier::Control:
        switch (event.place) {
        case TabKey:
            showTab((m_current + (withShift ? m_tabs.size() - 1 : 1)) % m_tabs.size());
            return true;
        case PageUp:
        case PageDown:
            showTab((m_current + (event.place == PageUp ? m_tabs.size() - 1 : 1)) % m_tabs.size());
            return true;
        case Equal:
        case KeypadPlus:
            tab->zoom(1);
            return true;
        case Minus:
        case KeypadMinus:
            tab->zoom(-1);
            return true;
        case Digit0:
            tab->zoom(0);
            return true;
        case Digit9:
            showTab(m_tabs.size() - 1);
            return true;
        }
        if (event.place >= Digit1 && event.place <= Digit8) {
            showTab(event.place - Digit1);
            return true;
        }
        switch (letterOf(event)) {
        case 'l':
            beginEditing();
            return true;
        case 'r':
            tab->reload();
            return true;
        case 't':
            openEmptyTab();
            return true;
        case 'w':
            closeTab(m_current);
            return true;
        }
        break;
    case Modifier::Alt:
        if (event.place == Left || event.place == Right) {
            event.place == Left ? tab->goBack() : tab->goForward();
            return true;
        }
        break;
    case 0:
        if (event.place == F5) {
            tab->reload();
            return true;
        }
        if (event.place == F6) {
            m_isEditing ? endEditing() : beginEditing();
            return true;
        }
        if (event.place == Escape && !m_isEditing && tab->isLoading()) {
            tab->stop();
            return true;
        }
        break;
    }
    return false;
}

void Window::handleFieldKey(const Event& event)
{
    using Unit = LineEdit::Unit;
    bool withShift = event.modifiers & Modifier::Shift;
    auto unit = event.modifiers & Modifier::Control ? Unit::Word : Unit::Character;
    switch (event.place) {
    case Escape:
        setNotice({ });
        endEditing();
        return;
    case Enter:
    case KeypadEnter:
        return go();
    case TabKey:
        return endEditing();
    case Backspace:
    case Delete:
        m_edit.erase(unit, event.place == Delete);
        break;
    case Left:
    case Right:
        m_edit.move(unit, event.place == Right, withShift);
        break;
    case Home:
    case End:
        m_edit.move(Unit::Line, event.place == End, withShift);
        break;
    default:
        if (event.modifiers & (Modifier::Control | Modifier::Alt | Modifier::Super)) {
            if (event.modifiers == Modifier::Control && letterOf(event) == 'a')
                m_edit.selectAll();
        } else if (event.character >= 0x20 && event.character != 0x7F)
            m_edit.insert(String::fromCodePoint(event.character));
    }
    if (!m_notice.isEmpty())
        setNotice({ });
    keepCaretInField();
    damage(fieldRect());
}

void Window::handleButton(const Event& event)
{
    if (!event.isDown) {
        if (event.button == m_pressedButton && std::exchange(m_pressed, Place::Nowhere) == Place::Page)
            sendMouse(event, kWKEventMouseUp);
        return;
    }
    // One button at a time: a second one that goes down before the first is up says nothing.
    if (m_pressed != Place::Nowhere)
        return;
    auto hit = hitTest(event.position);
    m_pressed = hit.place;
    m_pressedButton = event.button;

    if (event.button == Button::Back || event.button == Button::Forward) {
        m_pressed = Place::Nowhere;
        event.button == Button::Back ? current()->goBack() : current()->goForward();
        return;
    }
    if (hit.place == Place::Page) {
        setNotice({ });
        endEditing();
        return sendMouse(event, kWKEventMouseDown);
    }
    if (hit.place == Place::Tab && event.button == Button::Middle)
        return closeTab(hit.tab);
    if (event.button != Button::Left)
        return;

    auto* tab = current();
    switch (hit.place) {
    case Place::Tab:
        if (hit.tab != m_current)
            showTab(hit.tab);
        break;
    case Place::NewTab:
        openEmptyTab();
        break;
    case Place::Back:
        if (tab->canGoBack())
            tab->goBack();
        break;
    case Place::Forward:
        if (tab->canGoForward())
            tab->goForward();
        break;
    case Place::Reload:
        tab->isLoading() ? tab->stop() : tab->reload();
        break;
    case Place::Field:
        // The first click takes all of the address, the next one a place in it.
        if (!m_isEditing) {
            beginEditing();
            m_pressed = Place::Tab;
        } else {
            m_edit.place(Ink::offsetAt(m_edit.text(), Type::Address, event.position.x() - fieldTextRect().x() + m_fieldScroll), event.modifiers & Modifier::Shift);
            keepCaretInField();
            damage(fieldRect());
        }
        break;
    case Place::Notice:
        setNotice({ });
        break;
    case Place::Page:
    case Place::Nowhere:
        break;
    }
}

static WKPoint toPage(IntPoint point, int top)
{
    return WKPointMake(point.x(), point.y() - top);
}

void Window::sendMouse(const Event& event, int type)
{
    auto button = type == kWKEventMouseMove ? (m_pressed == Place::Page ? m_pressedButton : Button::None) : event.button;
    if (type == kWKEventMouseDown) {
        static constexpr auto longest = 500_ms;
        static constexpr int farthest = 4;
        auto way = event.position - m_clickPosition;
        auto now = MonotonicTime::now();
        bool isNext = button == m_clickButton && now - m_clickTime < longest && std::abs(way.width()) <= farthest && std::abs(way.height()) <= farthest;
        m_clicks = isNext ? m_clicks + 1 : 1;
        m_clickButton = button;
        m_clickPosition = event.position;
        m_clickTime = now;
    }
    auto wkButton = button == Button::Left ? kWKEventMouseButtonLeftButton
        : button == Button::Middle ? kWKEventMouseButtonMiddleButton
        : button == Button::Right ? kWKEventMouseButtonRightButton
        : kWKEventMouseButtonNoButton;
    if (current())
        WKPageHandleMouseEvent(current()->page(), WKMouseEventMake(type, wkButton, toPage(event.position, pageTop), type == kWKEventMouseMove ? 0 : m_clicks, event.modifiers));
}

void Window::sendWheel(const Event& event)
{
    static constexpr int step = 60;
    bool isSideways = event.modifiers & Modifier::Shift;
    auto way = [&](int length) {
        return isSideways ? WKSizeMake(length, 0) : WKSizeMake(0, length);
    };
    if (current())
        WKPageHandleWheelEvent(current()->page(), WKWheelEventMake(kWKEventWheel, toPage(event.position, pageTop), way(event.notches * step), way(event.notches), event.modifiers));
}

// The address line.

void Window::beginEditing()
{
    m_isEditing = true;
    m_edit.setText(current() ? current()->address().string() : String { });
    m_edit.selectAll();
    m_fieldScroll = 0;
    keepCaretInField();
    updateStates();
    damageLines();
}

void Window::endEditing()
{
    if (!std::exchange(m_isEditing, false))
        return;
    m_edit.setText({ });
    updateStates();
    damageLines();
}

void Window::go()
{
    auto destination = destinationFor(m_edit.text());
    if (!destination.problem.isNull())
        return setNotice(destination.problem);
    if (destination.url.isEmpty() || !current())
        return;
    endEditing();
    setNotice({ });
    current()->load(destination.url);
}

void Window::keepCaretInField()
{
    // A window that has no size yet, or a very small one, has no room for the text at all.
    int width = std::max(fieldTextRect().width(), 2);
    int caret = std::ceil(Ink::width(StringView { m_edit.text() }.left(m_edit.caret()), Type::Address));
    int all = std::ceil(Ink::width(m_edit.text(), Type::Address));
    m_fieldScroll = std::clamp(m_fieldScroll, std::max(caret - width + 2, 0), caret);
    m_fieldScroll = std::min(m_fieldScroll, std::max(all - width + 2, 0));
}

void Window::setNotice(const String& words)
{
    if (words.isEmpty() && m_notice.isEmpty())
        return;
    damage(noticeRect());
    m_notice = oneLine(words);
    damage(noticeRect());
}

// Painting.

void Window::pictureIsHere(Picture picture, bool isNew)
{
    m_picture = picture;
    if (picture.isEmpty())
        return;
    if (std::exchange(m_size, picture.size) != picture.size) {
        for (auto& tab : m_tabs)
            tab->setSize(pageRect().size());
        keepCaretInField();
        isNew = true;
    }
    if (isNew)
        m_damage = IntRect { { }, m_size };
    schedulePaint();
}

void Window::closeWasAsked()
{
    WKRunLoopStopMain();
}

auto Window::state() const -> State
{
    auto* tab = current();
    return { m_tabs.size(), tab ? static_cast<int>(WKPageGetProcessIdentifier(tab->page())) : 0 };
}

void Window::screenIsGone()
{
    fputs("boosty: the window was closed by the display\n", stderr);
    WKRunLoopStopMain();
}

void Window::damage(const IntRect& rect)
{
    auto inside = intersection(rect, { { }, m_size });
    if (inside.isEmpty())
        return;
    m_damage.unite(inside);
    schedulePaint();
}

// What changes in one turn of the loop is painted once.
void Window::schedulePaint()
{
    if (m_picture.isEmpty() || m_damage.isEmpty() || std::exchange(m_isPaintScheduled, true))
        return;
    RunLoop::mainSingleton().dispatch([this] {
        m_isPaintScheduled = false;
        paint();
    });
}

void Window::paint()
{
    if (m_picture.isEmpty() || m_damage.isEmpty())
        return;
    static constexpr size_t most = 16;
    Vector<IntRect> rects { m_damage.rects().span() };
    if (rects.size() > most)
        rects = Vector<IntRect> { m_damage.bounds() };
    m_damage = { };

    for (auto& rect : rects) {
        Ink ink { m_picture, rect };
        if (rect.y() < tabLine)
            paintTabs(ink);
        if (rect.y() < pageTop && rect.maxY() > tabLine)
            paintAddress(ink);
        if (auto page = intersection(rect, pageRect()); !page.isEmpty())
            paintPage(page);
        if (rect.intersects(noticeRect()))
            paintNotice(ink);
    }
    m_picture = { };
    m_screen->show(rects);
}

void Window::paintTabs(Ink& ink)
{
    ink.fill({ 0, 0, m_size.width(), tabLine }, m_colors.lifted);
    ink.fill({ 0, tabLine - 1, m_size.width(), 1 }, m_colors.line);
    for (size_t i = 0; i < m_tabs.size(); ++i) {
        auto rect = tabRect(i);
        bool isOpen = i == m_current;
        if (isOpen) {
            // It has no line below: it goes on in the address line.
            ink.fill({ rect.x(), 0, rect.width(), tabLine }, m_colors.ground);
            ink.fill({ rect.x(), 0, rect.width(), 2 }, m_isActive ? m_colors.accent : m_colors.line);
        }
        ink.fill({ rect.maxX() - 1, 0, 1, tabLine }, m_colors.line);
        static constexpr int padding = 10;
        IntRect text { rect.x() + padding, 1, std::max(rect.width() - 2 * padding, 0), tabLine - 2 };
        ink.text(nameOf(*m_tabs[i]), text, isOpen ? Type::OpenTab : Type::Tab, isOpen ? m_colors.ink : m_colors.quiet);
    }
    ink.sign(Ink::Sign::Plus, newTabRect(), m_colors.quiet);
}

void Window::paintAddress(Ink& ink)
{
    ink.fill({ 0, tabLine, m_size.width(), addressLine }, m_colors.ground);
    ink.fill({ 0, pageTop - 1, m_size.width(), 1 }, m_colors.line);
    auto* tab = current();
    ink.sign(Ink::Sign::Back, signRect(0), tab && tab->canGoBack() ? m_colors.quiet : m_colors.off);
    ink.sign(Ink::Sign::Forward, signRect(1), tab && tab->canGoForward() ? m_colors.quiet : m_colors.off);
    ink.sign(tab && tab->isLoading() ? Ink::Sign::Stop : Ink::Sign::Reload, signRect(2), tab && (tab->isLoading() || tab->canReload()) ? m_colors.quiet : m_colors.off);

    auto field = fieldRect();
    ink.fill(field, m_colors.field);
    ink.frame(field, m_isEditing && m_isActive ? m_colors.accent : m_colors.line);
    auto text = fieldTextRect();
    if (m_isEditing) {
        paintEdit(ink, text);
        return;
    }
    auto address = tab ? addressOf(*tab) : ShownAddress { };
    if (address.mark != ShownAddress::Mark::None) {
        bool isSecure = address.mark == ShownAddress::Mark::Secure;
        ink.sign(isSecure ? Ink::Sign::Lock : Ink::Sign::NoLock, { field.x() + 8, field.y(), 16, field.height() }, isSecure ? m_colors.secure : m_colors.warning);
    }

    // The site is shown to its end whatever else has to go: that is where it says whose it is.
    int siteWidth = std::ceil(Ink::width(address.site, Type::Site));
    int beforeWidth = std::ceil(Ink::width(address.before, Type::Address));
    int room = text.width();
    int x = text.x();
    if (beforeWidth && siteWidth < room)
        x = ink.text(address.before, { x, text.y(), std::min(beforeWidth, room - siteWidth), text.height() }, Type::Address, m_colors.dim, Ink::Cut::Start);
    x = ink.text(address.site, { x, text.y(), text.maxX() - x, text.height() }, Type::Site, m_colors.ink, Ink::Cut::Start);
    if (x < text.maxX())
        ink.text(address.after, { x, text.y(), text.maxX() - x, text.height() }, Type::Address, m_colors.dim);
}

void Window::paintEdit(Ink& ink, const IntRect& box)
{
    auto& text = m_edit.text();
    auto at = [&](unsigned offset) {
        return box.x() - m_fieldScroll + static_cast<int>(std::round(Ink::width(StringView { text }.left(offset), Type::Address)));
    };
    if (m_edit.hasSelection()) {
        int from = std::max(at(m_edit.selectionStart()), box.x()), to = std::min(at(m_edit.selectionEnd()), box.maxX());
        ink.fill({ from, box.y() + 3, std::max(to - from, 0), box.height() - 6 }, m_colors.selection);
    }
    if (text.isEmpty())
        ink.text("Address"_s, box, Type::Address, m_colors.dim);
    ink.line(text, box, m_fieldScroll, Type::Address, m_colors.ink);
    if (m_isActive)
        ink.fill({ std::min(at(m_edit.caret()), box.maxX() - 1), box.y() + 3, 1, box.height() - 6 }, m_colors.accent);
}

void Window::paintNotice(Ink& ink)
{
    auto rect = noticeRect();
    ink.fill(rect, m_colors.lifted);
    ink.fill({ rect.x(), rect.maxY() - 1, rect.width(), 1 }, m_colors.line);
    ink.text(m_notice, { rect.x() + 14, rect.y(), std::max(rect.width() - 28, 0), rect.height() - 1 }, Type::Tab, m_colors.warning);
}

void Window::paintPage(const IntRect& rect)
{
    auto* tab = current();
    if (tab && tab->hasPage() && tab->trouble().heading.isNull()) {
        auto part = rect;
        part.move(0, -pageTop);
        return tab->paint(m_picture, pageTop, part);
    }
    Ink ink { m_picture, rect };
    ink.fill(rect, m_colors.ground);
    if (!tab || tab->trouble().heading.isNull())
        return;
    auto page = pageRect();
    int width = std::min(page.width() - 48, 640);
    if (width <= 0)
        return;
    ink.text(oneLine(tab->trouble().heading), { page.x() + 24, page.y() + 40, width, 30 }, Type::Heading, m_colors.ink);
    int y = page.y() + 78;
    for (auto& line : Ink::linesOf(oneLine(tab->trouble().words), Type::Words, width)) {
        ink.text(line, { page.x() + 24, y, width, 22 }, Type::Words, m_colors.quiet);
        y += 22;
    }
}

} // namespace Boosty
