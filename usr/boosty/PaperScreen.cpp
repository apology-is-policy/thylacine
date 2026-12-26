#include "config.h"
#include "Screen.h"

#include <cstdio>
#include <iostream>
#include <map>
#include <png.h>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>
#include <wtf/RunLoop.h>
#include <wtf/text/CString.h>

namespace Boosty {

// A screen for tests: paper, and a user who does what stands on the standard input, one step a line. Only what the window says that it changed gets onto
// the paper, so a change that it forgets is one that the test sees.
//
//   size W H | key PLACE CHARACTER MODIFIERS | type TEXT | press X Y | release X Y | click X Y [TIMES] | move X Y | wheel X Y NOTCHES | focus 0|1 | close
//   title TEXT    waits until the window has this title
//   still         waits until nothing has been shown for a third of a second
//   shot FILE     writes the paper
//   whole         asks for all of it again: nothing on the paper may change
//   tabs N        there are N tabs
//   process NAME  the page's process is called NAME from now on
//   other NAME    the page's process is not the one that was called NAME
//   say TEXT      writes TEXT, a mark in the output
//
// A step that waits for more than a minute ends the program with 1.
class PaperScreen final : public Screen {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(PaperScreen);
public:
    explicit PaperScreen(ScreenClient& client)
        : m_client(client)
    {
        resize({ 960, 640 });
        RunLoop::mainSingleton().dispatch([this] {
            returnPicture(true);
            nextStep();
        });
    }

private:
    using Clock = std::chrono::steady_clock;

    void resize(IntSize size)
    {
        m_size = size;
        m_pixels.assign(static_cast<size_t>(size.width()) * size.height(), 0xFFFF00FF);
        m_paper = m_pixels;
    }

    void returnPicture(bool isNew)
    {
        m_isPictureOut = true;
        m_client.pictureIsHere({ m_pixels.data(), m_size }, isNew);
    }

    void later(int milliseconds, Function<void()>&& function)
    {
        RunLoop::mainSingleton().dispatchAfter(Seconds::fromMilliseconds(milliseconds), WTF::move(function));
    }

    void show(const Vector<IntRect>& changed) final
    {
        RELEASE_ASSERT(m_isPictureOut);
        m_isPictureOut = false;
        IntRect all { { }, m_size };
        for (auto& rect : changed) {
            RELEASE_ASSERT(!rect.isEmpty() && all.contains(rect));
            for (int y = rect.y(); y < rect.maxY(); ++y) {
                auto* row = m_pixels.data() + static_cast<size_t>(y) * m_size.width();
                std::copy(row + rect.x(), row + rect.maxX(), m_paper.data() + (row - m_pixels.data()) + rect.x());
            }
        }
        m_lastShown = Clock::now();
        ++m_shown;
        later(4, [this] {
            if (auto size = std::exchange(m_newSize, { }); !size.isEmpty()) {
                resize(size);
                return returnPicture(true);
            }
            returnPicture(std::exchange(m_isStale, false));
        });
    }

    void setTitle(const String& title) final { m_title = title.utf8().data(); }

    void nextStep()
    {
        std::string line;
        if (!std::getline(std::cin, line)) {
            printf("paper: %u pictures shown\n", m_shown);
            return m_client.closeWasAsked();
        }
        m_stepBegan = Clock::now();
        doStep(line);
    }

    void soon() { later(10, [this] { nextStep(); }); }

    void waitFor(const std::string& line, Function<bool()>&& isTrue)
    {
        if (isTrue())
            return soon();
        if (Clock::now() - m_stepBegan > std::chrono::minutes(1)) {
            printf("paper: waited too long: %s; the title is \"%s\"\n", line.c_str(), m_title.c_str());
            fflush(stdout);
            _exit(1);
        }
        later(20, [this, line, isTrue = WTF::move(isTrue)] mutable { waitFor(line, WTF::move(isTrue)); });
    }

    void press(Event::Button button, bool isDown)
    {
        Event event;
        event.kind = Event::Kind::PointerButton;
        event.button = button;
        event.isDown = isDown;
        event.position = m_position;
        m_client.handle(event);
    }

    void moveTo(std::istream& words)
    {
        int x = 0, y = 0;
        words >> x >> y;
        Event event;
        event.kind = Event::Kind::PointerMove;
        event.position = m_position = { x, y };
        m_client.handle(event);
    }

    void key(uint16_t place, char32_t character, unsigned modifiers)
    {
        Event event;
        event.place = place;
        event.character = character;
        event.modifiers = modifiers;
        event.isDown = true;
        m_client.handle(event);
        event.isDown = false;
        m_client.handle(event);
    }

    void write(const std::string& path)
    {
        png_image image { };
        image.version = PNG_IMAGE_VERSION;
        image.width = m_size.width();
        image.height = m_size.height();
        image.format = PNG_FORMAT_BGRA;
        bool isWritten = png_image_write_to_file(&image, path.c_str(), 0, m_paper.data(), 0, nullptr);
        printf("paper: %s, %d x %d%s\n", path.c_str(), m_size.width(), m_size.height(), isWritten ? "" : ": not written");
    }

    void doStep(const std::string& line)
    {
        std::istringstream words { line };
        std::string step;
        words >> step;
        auto rest = line.size() > step.size() ? line.substr(step.size() + 1) : std::string { };

        if (step == "size") {
            int width = 0, height = 0;
            words >> width >> height;
            m_newSize = { width, height };
            if (std::exchange(m_isPictureOut, false)) {
                m_client.pictureIsHere({ }, false);
                resize(std::exchange(m_newSize, { }));
                returnPicture(true);
            }
        } else if (step == "key") {
            unsigned place = 0, character = 0, modifiers = 0;
            words >> place >> character >> modifiers;
            key(place, character, modifiers);
        } else if (step == "type") {
            auto text = String::fromUTF8(rest.c_str());
            for (auto character : StringView { text }.codePoints())
                key(0, character, 0);
        } else if (step == "press" || step == "release") {
            moveTo(words);
            press(Event::Button::Left, step == "press");
        } else if (step == "click") {
            moveTo(words);
            int times = 1;
            words >> times;
            for (times = std::max(times, 1); times; --times) {
                press(Event::Button::Left, true);
                press(Event::Button::Left, false);
            }
        } else if (step == "middle") {
            moveTo(words);
            press(Event::Button::Middle, true);
            press(Event::Button::Middle, false);
        } else if (step == "move")
            moveTo(words);
        else if (step == "wheel") {
            moveTo(words);
            Event event;
            event.kind = Event::Kind::Wheel;
            event.position = m_position;
            words >> event.notches;
            m_client.handle(event);
        } else if (step == "focus") {
            Event event;
            event.kind = Event::Kind::Focus;
            words >> event.isDown;
            m_client.handle(event);
        } else if (step == "close")
            return m_client.closeWasAsked();
        else if (step == "title")
            return waitFor(line, [this, rest] { return m_title == rest; });
        else if (step == "color") {
            size_t x = 0, y = 0;
            uint32_t wanted = 0;
            words >> x >> y >> std::hex >> wanted;
            if (words.fail() || x >= static_cast<size_t>(m_size.width()) || y >= static_cast<size_t>(m_size.height()))
                printf("paper: wrong: %s, there is no such place\n", line.c_str());
            else
                return waitFor(line, [this, x, y, wanted] { return (m_paper[y * m_size.width() + x] & 0xFFFFFF) == wanted; });
        } else if (step == "still") {
            m_lastShown = Clock::now();
            return waitFor(line, [this] { return Clock::now() - m_lastShown > std::chrono::milliseconds(330); });
        } else if (step == "shot")
            write(rest);
        else if (step == "whole") {
            m_before = m_paper;
            if (m_isPictureOut)
                m_client.pictureIsHere({ m_pixels.data(), m_size }, true);
            else
                m_isStale = true;
            m_lastShown = Clock::now();
            return waitFor(line, [this] {
                if (Clock::now() - m_lastShown <= std::chrono::milliseconds(330))
                    return false;
                size_t wrong = 0;
                for (size_t i = 0; i < m_paper.size(); ++i)
                    wrong += m_paper[i] != m_before[i];
                printf("paper: %zu pixels were not told of\n", wrong);
                return true;
            });
        } else if (step == "tabs") {
            size_t wanted = 0;
            words >> wanted;
            if (auto there = m_client.state().tabs; there != wanted)
                printf("paper: wrong: %s, there are %zu\n", line.c_str(), there);
        } else if (step == "process")
            m_processes[rest] = m_client.state().pageProcess;
        else if (step == "other") {
            auto named = m_processes.find(rest);
            int process = m_client.state().pageProcess;
            if (process <= 0 || named == m_processes.end() || named->second <= 0 || process == named->second)
                printf("paper: wrong: %s, it is %d\n", line.c_str(), process);
        } else if (step == "say")
            printf("paper: %s\n", rest.c_str());
        else if (!step.empty() && step[0] != '#') {
            printf("paper: no such step: %s\n", line.c_str());
            fflush(stdout);
            _exit(2);
        }
        soon();
    }

    ScreenClient& m_client;
    IntSize m_size;
    IntSize m_newSize;
    std::vector<uint32_t> m_pixels;
    std::vector<uint32_t> m_paper;
    std::vector<uint32_t> m_before;
    std::string m_title;
    std::map<std::string, int> m_processes;
    IntPoint m_position;
    Clock::time_point m_lastShown;
    Clock::time_point m_stepBegan;
    unsigned m_shown { 0 };
    bool m_isPictureOut { false };
    bool m_isStale { false };
};

std::unique_ptr<Screen> Screen::open(ScreenClient& client)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    return makeUnique<PaperScreen>(client);
}

} // namespace Boosty
