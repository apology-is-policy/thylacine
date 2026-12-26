// tiletest: TileScreen.cpp over a display that is not there. The display's client (thyla_tap.h) is played by the functions below, which can refuse, be slow or
// die, so what the window does then is tried on any system.
#include "config.h"
#include "Screen.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>
#include <wtf/MainThread.h>
#include <wtf/RunLoop.h>
#include <wtf/Threading.h>
extern "C" {
#include <thyla_tap.h>
}

using Clock = std::chrono::steady_clock;

namespace {

struct Display {
    std::mutex lock;
    std::condition_variable changed;
    std::deque<ThylaEvent> events;
    std::vector<uint32_t> pixels;
    std::string title;
    std::vector<std::pair<int, int>> sizes; // that were asked for
    int opened { 0 }, closed { 0 }, shown { 0 }, titles { 0 };
    int refusedPictures { 0 }, refusedSizes { 0 }, staleSizes { 0 }; // the next so many
    bool isRetired { false }; // the surface: its reader sees the end
    bool isDead { false }; // every call fails
    bool isAway { false }; // nobody opens a surface
    bool hangs { false }; // no call comes back
};
Display* display;

int isRefused(int& times)
{
    return times ? times-- : 0;
}

void put(ThylaTap* tap, uint32_t width, uint32_t height)
{
    display->pixels.assign(static_cast<size_t>(width) * height, 0);
    tap->w = width;
    tap->h = height;
    tap->map_va = reinterpret_cast<uintptr_t>(display->pixels.data());
}

using Held = std::unique_lock<std::mutex>;
void comeBack(Held& held)
{
    display->changed.wait(held, [] { return !display->hangs; });
}

} // namespace

extern "C" {

int thyla_tap_open(ThylaTap* tap, uint32_t width, uint32_t height)
{
    Held held { display->lock };
    if (display->isAway)
        return -1;
    ++display->opened;
    display->isRetired = display->isDead = false;
    display->events.clear();
    put(tap, width, height);
    return 0;
}

int thyla_tap_open_within(ThylaTap* tap, uint32_t width, uint32_t height, uint32_t)
{
    {
        Held held { display->lock };
        display->changed.wait_for(held, std::chrono::seconds(2), [] { return !display->isAway; });
    }
    return thyla_tap_open(tap, width, height);
}

int thyla_tap_present(ThylaTap*, const ThylaRect*, int)
{
    Held held { display->lock };
    comeBack(held);
    if (display->isDead || display->isRetired || isRefused(display->refusedPictures))
        return -1;
    ++display->shown;
    return 0;
}

int thyla_tap_reweave(ThylaTap* tap, uint32_t width, uint32_t height, uint16_t)
{
    Held held { display->lock };
    comeBack(held);
    display->sizes.push_back({ width, height });
    if (display->isDead || isRefused(display->refusedSizes))
        return -1;
    if (isRefused(display->staleSizes))
        return -2;
    put(tap, width, height);
    return 0;
}

int thyla_tap_title(ThylaTap*, const char* title)
{
    Held held { display->lock };
    comeBack(held);
    display->title = title;
    ++display->titles;
    return 0;
}

int thyla_tap_read_events(ThylaTap*, ThylaEvent* events, int most)
{
    Held held { display->lock };
    display->changed.wait(held, [] { return !display->events.empty() || display->isRetired || display->isDead; });
    if (display->isDead)
        return -5;
    int count = 0;
    for (; count < most && !display->events.empty(); display->events.pop_front())
        events[count++] = display->events.front();
    return count;
}

void thyla_tap_request_close(ThylaTap*)
{
    Held held { display->lock };
    comeBack(held);
    display->isRetired = true;
    display->changed.notify_all();
}

void thyla_tap_close(ThylaTap*)
{
    Held held { display->lock };
    comeBack(held);
    ++display->closed;
}

}

namespace {

using namespace Boosty;

struct Client final : ScreenClient {
    void handle(const Event& event) final { events.append(event); }
    void pictureIsHere(Picture given, bool isNew) final
    {
        picture = given;
        if (picture.isEmpty())
            return void(++taken);
        ++given_;
        news += isNew;
    }
    void closeWasAsked() final { ++asked; }
    void screenIsGone() final { ++gone; }
    State state() const final { return { }; }

    Vector<Event> events;
    Picture picture;
    int given_ { 0 }, news { 0 }, taken { 0 }, asked { 0 }, gone { 0 };
};

int red;
void say(bool isGood, const char* what)
{
    printf("TILE %s %s\n", isGood ? "ok" : "RED", what);
    red += !isGood;
}

template<typename Condition> bool comes(Condition&& isThere, int milliseconds = 5000)
{
    for (auto begin = Clock::now(); Clock::now() - begin < std::chrono::milliseconds(milliseconds);) {
        if (isThere())
            return true;
        RunLoop::cycle();
        usleep(500);
    }
    return isThere();
}

void never(int milliseconds) { comes([] { return false; }, milliseconds); }

template<typename Function> auto with(Function&& function)
{
    Held held { display->lock };
    auto result = function();
    display->changed.notify_all();
    return result;
}

void send(uint16_t kind, uint16_t code, uint32_t value, uint32_t rune = 0)
{
    with([&] { display->events.push_back({ kind, code, value, rune, 0, 0, 0 }); return 0; });
}
void offer(uint32_t width, uint32_t height, uint16_t serial) { send(THYLA_TEV_CONFIGURE, serial, width << 16 | height); }

// A display and a window on it that has its first picture.
struct Run {
    Run()
    {
        display = new Display; // the threads of a run that hangs still have it
        screen = Screen::open(client);
        isOpen = screen && comes([&] { return !client.picture.isEmpty(); });
    }
    void show()
    {
        auto before = client.given_;
        client.picture = { };
        screen->show({ IntRect { 0, 0, 10, 10 } });
        isShown = comes([&] { return client.given_ > before; });
    }

    Client client;
    std::unique_ptr<Screen> screen;
    bool isOpen { false }, isShown { false };
};

bool has(Client& client, Event::Kind kind) { return client.events.containsIf([&](auto& event) { return event.kind == kind; }); }

} // namespace

int main()
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    WTF::initializeMainThread();
    RunLoop::initializeMain();

    {
        Run run;
        say(run.isOpen && run.client.news == 1 && run.client.picture.size == IntSize { 960, 640 }, "the first picture is there and new");
        run.show();
        say(run.isShown && run.client.news == 1 && display->shown == 1, "a picture that was shown comes back, and is not new");
        offer(500, 400, 7);
        say(comes([&] { return run.client.picture.size == IntSize { 500, 400 }; }) && run.client.taken == 1 && run.client.news == 2, "another size: the picture is taken away and comes back new");
        offer(500, 400, 7);
        say(comes([&] { return run.client.news == 3; }) && with([] { return display->sizes.size(); }) == 1, "the size that it has: the picture is asked for again");
        with([] { return display->staleSizes = 1; });
        offer(300, 200, 8);
        offer(310, 210, 9);
        say(comes([&] { return run.client.picture.size == IntSize { 310, 210 }; }), "the last of two sizes counts");

        send(THYLA_TEV_KEY, 30, 1, 'a');
        send(THYLA_TEV_KEY, 30, 2, 'a');
        send(THYLA_TEV_KEY, 30, 0);
        send(THYLA_TEV_SCROLL, 0, 0x7fffffff);
        send(THYLA_TEV_PTR_BTN, 0x112, 1);
        comes([&] { return run.client.events.size() == 5; });
        auto& events = run.client.events;
        say(events.size() == 5 && events[0].isDown && !events[0].isRepeat && events[0].character == 'a' && events[1].isDown && events[1].isRepeat && !events[2].isDown, "a key goes down, repeats and goes up");
        say(events.size() == 5 && events[3].notches == 100 && events[4].button == Event::Button::Middle, "the wheel's number has a bound, and the buttons have their names");

        run.screen->setTitle("a name"_s);
        say(comes([] { return with([] { return display->title; }) == "a name"; }), "the title is told");
        with([] { return display->isDead = true; });
        say(comes([&] { return with([] { return display->opened; }) == 2 && !run.client.picture.isEmpty(); }) && !run.client.gone, "the display died: the window is on the next one");
        say(has(run.client, Event::Kind::AllUp) && events.last().kind == Event::Kind::Focus && !events.last().isDown, "and nothing is held down any more");
        say(with([] { return display->titles; }) == 2 && run.client.picture.size == IntSize { 310, 210 }, "with its title and its size");
        run.show();
        say(run.isShown, "and it is painted there");

        auto begin = Clock::now();
        run.screen = nullptr;
        say(display->closed == 2 && Clock::now() - begin < std::chrono::seconds(1), "a window that is closed is closed at the display");
    }
    {
        Run run;
        with([] { return display->refusedSizes = 1; });
        offer(500, 400, 3);
        say(comes([&] { return with([] { return display->opened; }) == 2 && !run.client.picture.isEmpty(); }) && run.client.news == 2 && !run.client.gone, "a new size without pixels for it: the window begins anew");
        run.show();
        with([] { return display->refusedPictures = 1; });
        run.show();
        say(run.isShown && with([] { return display->opened; }) == 3 && !run.client.gone, "a picture that is refused: the window begins anew");
        with([] { return display->refusedPictures = 1000; });
        for (int i = 0; i < 5 && !run.client.gone && !run.client.picture.isEmpty(); ++i)
            run.show();
        say(run.client.gone == 1 && with([] { return display->opened; }) < 8, "a display that refuses every picture ends the window");
    }
    {
        Run run;
        with([] { return display->isRetired = true; });
        run.client.picture = { };
        run.screen->show({ IntRect { 0, 0, 10, 10 } });
        never(1000);
        say(run.client.gone == 1 && display->opened == 1, "a window that the display closed stays closed, also when a picture was on its way");
    }
    {
        Run run;
        with([] { return display->isAway = display->isDead = true; });
        say(comes([&] { return run.client.gone == 1; }), "no display comes back: the window is gone");
    }
    {
        Run run;
        with([] { return display->hangs = true; });
        auto begin = Clock::now();
        run.screen = nullptr;
        say(Clock::now() - begin < std::chrono::seconds(5), "a display that does not answer keeps nobody");
    }
    printf("TILE END %d red\n", red);
    fflush(stdout);
    _exit(red ? 1 : 0);
}
