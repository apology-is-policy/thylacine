#include "config.h"
#include "Address.h"
#include "Clipboard.h"
#include "Screen.h"

#include <WebKit/WKContextPrivateThylacine.h>
#include <WebKit/WKPagePrivateThylacine.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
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
//   size W H | key PLACE CHARACTER MODIFIERS | type TEXT | press X Y | release X Y (release! without a way there) | click X Y [TIMES] | move X Y | wheel X Y NOTCHES | focus 0|1 | close
//   down PLACE CHARACTER MODIFIERS | again PLACE CHARACTER MODIFIERS | up PLACE MODIFIERS: the parts of a key that is held. As on the display, what goes
//                 up has no character.
//   picture 0|1   take the picture back and keep it while input continues, or give it to the window again
//   lost          the display has died: no key and no button that is held will be told to go up
//   title TEXT    waits until the window has this title
//   together X Y X2 Y2  from now on: the picture in which the first place changes is one in which the second has changed too
//   still         waits until nothing has been shown for a third of a second
//   shot FILE     writes the paper
//   whole         asks for all of it again: nothing on the paper may change
//   tabs N        there are N tabs
//   asleep N      waits until N tabs have been put aside
//   short N       the user's memory is running short, and is so still when the browser asks for the first N times
//   list TEXT     waits until the user has the list TEXT before their eyes (Menu.h says how it is written), nothing for none
//   drags TEXT    waits until what the user drags has been painted as TEXT: "nothing" or "a picture", and "|taken" or "|refused"; nothing for none
//   saves TEXT    waits until the lines of the files that are saved have been painted as TEXT (Downloads.h), nothing for none
//   close?        asks the window to close when it may stay
//   find TEXT     waits until the finder has been painted as TEXT (Finder.h says how that is written), nothing for none
//   asks TEXT     waits until the user has the question TEXT before their eyes (Sheet.h says how it is written), nothing for none, and may answer it; "asks!" looks once
//   sees TEXT     the same as soon as it is there, when it takes no answer yet
//   process NAME  the page's process is called NAME from now on
//   same NAME     the page's process is the one that was called NAME; other NAME: it is not
//   line TEXT     waits until the address line has been painted as TEXT (Screen.h says how that is written); "line!" looks once
//   notice TEXT   waits until the window says TEXT, or something that begins with it when it ends in "..."; nothing for an empty one
//   trouble TEXT  the same for the heading that stands in the page's place
//   because TEXT  the same for the words below it
//   goes WORDS => ADDRESS     what the address line makes of the words, or "!SENTENCE" for what it says of them
//   shows ADDRESS => LINE     how an address would be shown: BEFORE|SITE|AFTER|SIGN. "N*x" in the address stands for N letters x
//   clip TEXT     somebody else copies TEXT; \\n in it is the end of a line, here and below
//   clip? TEXT    waits until the clipboard holds TEXT, or something that begins with it when it ends in "..."; "clip!" looks once
//   clipboard well | slow MS | dead | refuses     how it answers from now on
//   sh COMMAND    runs it, with the browser's process as $BROWSER and the page's as $PAGE; it has to end with 0
//   sleep MS
//   count        reports once what the front tab keeps for history and loads, in used/reserved bytes
//   say TEXT      writes TEXT, a mark in the output
//
// A step that waits for more than 40 seconds ends the program with 1.
class PaperClipboard final : public OwnClipboard {
public:
    enum class Mood : uint8_t { Well, Slow, Dead, Refuses };

    void setMood(Mood mood, Seconds pause = { })
    {
        m_mood = mood;
        m_pause = pause;
    }

    const String& text() const { return m_text; }

    // From another program.
    void take(String&& text)
    {
        m_text = WTF::move(text);
        ++m_which;
    }

    void paste(Pasted&& pasted) final
    {
        answer([pasted = WTF::move(pasted), content = Content { m_text, m_which }](bool isRefused) mutable {
            pasted(isRefused ? Content { .trouble = Trouble::Refused } : WTF::move(content));
        });
    }

private:
    void put(String&& text, Copied&& copied) final
    {
        if (m_mood != Mood::Refuses)
            take(WTF::move(text));
        answer([copied = WTF::move(copied), which = m_which](bool isRefused) {
            isRefused ? copied(Trouble::Refused, 0) : copied(Trouble::None, which);
        });
    }

    void answer(Function<void(bool isRefused)>&& function)
    {
        if (m_mood == Mood::Dead)
            return;
        RunLoop::mainSingleton().dispatchAfter(m_mood == Mood::Slow ? m_pause : 0_s, [function = WTF::move(function), isRefused = m_mood == Mood::Refuses] {
            function(isRefused);
        });
    }

    Mood m_mood { Mood::Well };
    Seconds m_pause;
};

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

    void returnPicture(bool isNew = false)
    {
        if (auto size = std::exchange(m_newSize, { }); !size.isEmpty()) {
            resize(size);
            isNew = true;
        }
        isNew |= std::exchange(m_isStale, false);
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
        if (m_together && pixelAt(m_together->first) != m_together->was) {
            if (pixelAt(m_together->second) == m_together->secondWas)
                printf("paper: wrong: a picture was shown in which only one of two places had changed\n");
            m_together = { };
        }
        later(4, [this, shown = m_shown] {
            // A picture step may already have returned this one, even if another has since been shown.
            if (!m_keepsPicture && !m_isPictureOut && shown == m_shown)
                returnPicture();
        });
    }

    void setTitle(const String& title) final { m_title = title.utf8().data(); }
    Clipboard& clipboard() final { return m_clipboard; }

    std::string clip() const { return words(makeStringByReplacingAll(m_clipboard.text(), '\n', "\\n"_s)); }

    void nextStep()
    {
        std::string line;
        if (!std::getline(std::cin, line)) {
            printf("paper: %u pictures shown\n", m_shown);
            return m_client.closeWasAsked();
        }
        m_stepBegan = Clock::now();
        // Who clicks sees the page first. "click!" does not wait for that.
        static constexpr std::array ofTheMouse { "click ", "press ", "middle ", "right ", "move " };
        if (std::ranges::any_of(ofTheMouse, [&](auto* word) { return line.starts_with(word); }))
            return waitFor(line, [this] { return !m_client.state().awaitsPicture; }, { }, [this, line] { doStep(line); });
        doStep(line);
    }

    void soon() { later(10, [this] { nextStep(); }); }

    void waitFor(const std::string& line, Function<bool()>&& isTrue, Function<std::string()>&& whatIs = { }, Function<void()>&& then = { })
    {
        if (isTrue())
            return then ? then() : soon();
        // Less than the engine waits for a server (a minute): an answer that comes from there is not the one that a step asks for.
        if (Clock::now() - m_stepBegan > std::chrono::seconds(40)) {
            printf("paper: waited too long: %s; the title is \"%s\"%s%s\n", line.c_str(), m_title.c_str(), whatIs ? "; it is " : "", whatIs ? whatIs().c_str() : "");
            fflush(stdout);
            _exit(1);
        }
        later(20, [this, line, isTrue = WTF::move(isTrue), whatIs = WTF::move(whatIs), then = WTF::move(then)] mutable {
            waitFor(line, WTF::move(isTrue), WTF::move(whatIs), WTF::move(then));
        });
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

    void key(uint16_t place, char32_t character, unsigned modifiers, bool isDown, bool isRepeat = false)
    {
        Event event;
        event.place = place;
        event.character = isDown ? character : 0;
        event.modifiers = modifiers;
        event.isDown = isDown;
        event.isRepeat = isRepeat;
        m_client.handle(event);
    }

    void key(uint16_t place, char32_t character, unsigned modifiers)
    {
        key(place, character, modifiers, true);
        key(place, character, modifiers, false);
    }

    static std::string words(const String& text)
    {
        auto utf8 = text.utf8();
        return { utf8.data(), utf8.length() };
    }

    static bool matches(const std::string& is, const std::string& wanted)
    {
        static const std::string more { "..." };
        if (wanted.size() > more.size() && wanted.ends_with(more))
            return is.starts_with(std::string_view { wanted }.substr(0, wanted.size() - more.size()));
        return is == wanted;
    }

    void wrong(const std::string& line, const std::string& is) { printf("paper: wrong: %s, it is \"%s\"\n", line.c_str(), is.c_str()); }

    // "goes A => B" and "shows A => B".
    void look(const std::string& step, const std::string& line, const std::string& rest)
    {
        static const std::string arrow { " => " };
        auto at = rest.rfind(arrow);
        if (at == std::string::npos)
            return wrong(line, "no step without an arrow");
        auto from = rest.substr(0, at), wanted = rest.substr(at + arrow.size()), is = std::string { };
        if (step == "goes") {
            auto destination = destinationFor(String::fromUTF8(from.c_str()));
            is = destination.problem.isNull() ? words(destination.url.string()) : "!" + words(destination.problem);
        } else {
            if (auto star = from.find("*x"); star != std::string::npos) {
                auto first = star;
                while (first && std::isdigit(static_cast<unsigned char>(from[first - 1])))
                    --first;
                from.replace(first, star + 2 - first, std::string(std::stoul(from.substr(first, star - first)), 'x'));
            }
            // As a page's address comes from the engine.
            auto address = shownAddress(URL { String::fromUTF8(from.c_str()) }.string());
            static constexpr const char* marks[] = { "none", "lock", "open" };
            is = words(address.before) + '|' + words(address.site) + '|' + words(address.after) + '|' + marks[static_cast<size_t>(address.mark)];
        }
        if (!matches(is, wanted))
            wrong(line, is.substr(0, 300));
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

    void count() const
    {
        WKPageMemoryCount sample { };
        uint64_t tab = 0;
        bool kept = false;
        m_client.countForTesting(tab, kept, sample);
        if (!sample.complete) {
            printf("paper: count incomplete\n");
            return;
        }

        std::ostringstream line;
        line << "tab=" << tab << " kept=" << kept << " entries=" << sample.entries << " frames=" << sample.frames
             << " savedFrames=" << sample.savedFrames << " mapped=" << sample.mapped << " navigations=" << sample.navigations << " slices=" << sample.slices;
        auto pair = [&](const char* name, WKPageBytes bytes) {
            line << ' ' << name << '=' << bytes.used << '/' << bytes.reserved;
        };
        pair("list", sample.list);
        pair("history", sample.history);
        pair("separate", sample.separate);
        pair("current", sample.current);
        pair("largest", sample.largest);
        pair("saved", sample.saved);
        pair("loads", sample.loads);
        printf("paper: count %s\n", line.str().c_str());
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
        } else if (step == "picture" && (rest == "0" || rest == "1")) {
            if (rest == "0") {
                m_keepsPicture = true;
                if (std::exchange(m_isPictureOut, false))
                    m_client.pictureIsHere({ }, false);
            } else if (std::exchange(m_keepsPicture, false))
                returnPicture();
        } else if (step == "key") {
            unsigned place = 0, character = 0, modifiers = 0;
            words >> place >> character >> modifiers;
            key(place, character, modifiers);
        } else if (step == "down" || step == "again") {
            unsigned place = 0, character = 0, modifiers = 0;
            words >> place >> character >> modifiers;
            key(place, character, modifiers, true, step == "again");
        } else if (step == "up") {
            unsigned place = 0, modifiers = 0;
            words >> place >> modifiers;
            key(place, 0, modifiers, false);
        } else if (step == "lost") {
            Event event;
            event.kind = Event::Kind::AllUp;
            m_client.handle(event);
            event.kind = Event::Kind::Focus;
            m_client.handle(event);
        } else if (step == "line")
            return waitFor(line, [this, rest] { return matches(PaperScreen::words(m_client.state().line), rest); }, [this] { return PaperScreen::words(m_client.state().line); });
        else if (step == "line!") {
            if (auto is = PaperScreen::words(m_client.state().line); !matches(is, rest))
                wrong(line, is);
        } else if (step == "notice")
            return waitFor(line, [this, rest] { return matches(PaperScreen::words(m_client.state().notice), rest); }, [this] { return PaperScreen::words(m_client.state().notice); });
        else if (step == "notice!") {
            if (auto is = PaperScreen::words(m_client.state().notice); !matches(is, rest))
                wrong(line, is);
        } else if (step == "trouble")
            return waitFor(line, [this, rest] { return matches(PaperScreen::words(m_client.state().trouble), rest); }, [this] { return PaperScreen::words(m_client.state().trouble); });
        else if (step == "loading")
            return waitFor(line, [this, rest] { return m_client.state().isLoading == (rest == "1"); });
        else if (step == "loading!") {
            if (m_client.state().isLoading != (rest == "1"))
                wrong(line, m_client.state().isLoading ? "1" : "0");
        } else if (step == "losses!") {
            if (auto is = std::to_string(m_client.state().timesLost); is != rest)
                wrong(line, is);
        } else if (step == "because")
            return waitFor(line, [this, rest] { return matches(PaperScreen::words(m_client.state().reason), rest); }, [this] { return PaperScreen::words(m_client.state().reason); });
        else if (step == "clip")
            m_clipboard.take(makeStringByReplacingAll(String::fromUTF8(rest.c_str()), "\\n"_s, "\n"_s));
        else if (step == "clip?")
            return waitFor(line, [this, rest] { return matches(clip(), rest); }, [this] { return clip(); });
        else if (step == "clip!") {
            if (auto is = clip(); !matches(is, rest))
                wrong(line, is);
        } else if (step == "clipboard") {
            std::string mood;
            int pause = 0;
            words >> mood >> pause;
            using Mood = PaperClipboard::Mood;
            m_clipboard.setMood(mood == "slow" ? Mood::Slow : mood == "dead" ? Mood::Dead : mood == "refuses" ? Mood::Refuses : Mood::Well, Seconds::fromMilliseconds(pause));
        } else if (step == "goes" || step == "shows")
            look(step, line, rest);
        else if (step == "sh") {
            setenv("BROWSER", std::to_string(getpid()).c_str(), 1);
            setenv("PAGE", std::to_string(m_client.state().pageProcess).c_str(), 1);
            if (int result = std::system(rest.c_str()))
                wrong(line, std::to_string(result));
        } else if (step == "sleep") {
            int milliseconds = 0;
            words >> milliseconds;
            return later(milliseconds, [this] { nextStep(); });
        } else if (step == "type") {
            auto text = String::fromUTF8(rest.c_str());
            for (auto character : StringView { text }.codePoints())
                key(0, character, 0);
        } else if (step == "release!") { // the pointer comes there and is let go in one
            int x = 0, y = 0;
            words >> x >> y;
            m_position = { x, y };
            press(Event::Button::Left, false);
        } else if (step == "press" || step == "release") {
            moveTo(words);
            press(Event::Button::Left, step == "press");
        } else if (step == "click" || step == "click!") {
            moveTo(words);
            int times = 1;
            words >> times;
            for (times = std::max(times, 1); times; --times) {
                press(Event::Button::Left, true);
                press(Event::Button::Left, false);
            }
        } else if (step == "middle" || step == "right") {
            auto button = step == "middle" ? Event::Button::Middle : Event::Button::Right;
            moveTo(words);
            press(button, true);
            press(button, false);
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
        } else if (step == "close?")
            m_client.closeWasAsked();
        else if (step == "close")
            return m_client.closeWasAsked();
        else if (step == "title")
            return waitFor(line, [this, rest] { return m_title == rest; });
        else if (step == "color" || step == "color!") {
            size_t x = 0, y = 0;
            uint32_t wanted = 0;
            words >> x >> y >> std::hex >> wanted;
            if (words.fail() || x >= static_cast<size_t>(m_size.width()) || y >= static_cast<size_t>(m_size.height()))
                printf("paper: wrong: %s, there is no such place\n", line.c_str());
            else if (auto is = m_paper[y * m_size.width() + x] & 0xFFFFFF; step == "color!") {
                if (is != wanted)
                    printf("paper: wrong: %s, it is %06x\n", line.c_str(), is);
            } else
                return waitFor(line, [this, x, y, wanted] { return (m_paper[y * m_size.width() + x] & 0xFFFFFF) == wanted; });
        } else if (step == "together") {
            int x = 0, y = 0, x2 = 0, y2 = 0;
            words >> x >> y >> x2 >> y2;
            RELEASE_ASSERT((IntRect { { }, m_size }).contains(IntPoint { x, y }) && (IntRect { { }, m_size }).contains(IntPoint { x2, y2 }));
            m_together = Together { { x, y }, { x2, y2 }, pixelAt({ x, y }), pixelAt({ x2, y2 }) };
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
        } else if (step == "list")
            return waitFor(line, [this, rest] { return matches(PaperScreen::words(m_client.state().list), rest); }, [this] { return PaperScreen::words(m_client.state().list); });
        else if (step == "saves")
            return waitFor(line, [this, rest] { return matches(PaperScreen::words(m_client.state().files), rest); }, [this] { return PaperScreen::words(m_client.state().files); });
        else if (step == "drags")
            return waitFor(line, [this, rest = String::fromUTF8(rest.c_str())] { return m_client.state().drag == rest; });
        else if (step == "find")
            return waitFor(line, [this, rest] { return matches(PaperScreen::words(m_client.state().finder), rest); }, [this] { return PaperScreen::words(m_client.state().finder); });
        else if (step == "asks" || step == "sees")
            return waitFor(line, [this, rest, isSeen = step == "sees" || rest.empty()] { auto state = m_client.state(); return matches(PaperScreen::words(state.question), rest) && (isSeen || state.isQuestionReady); }, [this] { return PaperScreen::words(m_client.state().question); });
        else if (step == "asks!") {
            if (auto is = PaperScreen::words(m_client.state().question); !matches(is, rest))
                wrong(line, is);
        } else if (step == "asleep") {
            size_t wanted = 0;
            words >> wanted;
            return waitFor(line, [this, wanted] { return m_client.state().asleep == wanted; });
        } else if (step == "count")
            count();
        else if (step == "short") {
            unsigned times = 0;
            words >> times;
            WKContextPretendMemoryIsShort(times);
        } else if (step == "process")
            m_processes[rest] = m_client.state().pageProcess;
        else if (step == "same") {
            if (int process = m_client.state().pageProcess; process <= 0 || process != m_processes[rest])
                printf("paper: wrong: %s, it is %d\n", line.c_str(), process);
        } else if (step == "other") {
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
    PaperClipboard m_clipboard;
    IntPoint m_position;
    Clock::time_point m_lastShown;
    struct Together {
        IntPoint first;
        IntPoint second;
        uint32_t was { 0 };
        uint32_t secondWas { 0 };
    };
    std::optional<Together> m_together;
    uint32_t pixelAt(IntPoint point) const { return m_paper[static_cast<size_t>(point.y()) * m_size.width() + point.x()]; }
    Clock::time_point m_stepBegan;
    unsigned m_shown { 0 };
    bool m_isPictureOut { false };
    bool m_keepsPicture { false };
    bool m_isStale { false };
};

std::unique_ptr<Screen> Screen::open(ScreenClient& client)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    return makeUnique<PaperScreen>(client);
}

} // namespace Boosty
