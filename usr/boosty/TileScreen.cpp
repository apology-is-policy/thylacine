#include "config.h"
#include "Clipboard.h"
#include "Screen.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
extern "C" {
#include <thyla_tap.h>
}
#include <wtf/Box.h>
#include <wtf/MonotonicTime.h>
#include <wtf/RunLoop.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Threading.h>
#include <wtf/WorkQueue.h>
#include <wtf/text/CString.h>
#include <wtf/threads/BinarySemaphore.h>

namespace Boosty {

// Every call to the compositor may take as long as the compositor likes, so none is made on the main thread: the reader waits for events, and the queue
// presents, takes a new size and finds the compositor again after it has died. The surface belongs to the queue, everything else here to the main
// thread. That one has the surface's pixels between pictureIsHere() and show(), and in that time the queue does not touch them.
// A CString counts its users for one thread only: what crosses is a copy.
class Tile final : public ThreadSafeRefCounted<Tile> {
public:
    static RefPtr<Tile> open(ScreenClient& client)
    {
        Ref tile = adoptRef(*new Tile(client));
        // Any size will do. The compositor answers with the tile's.
        if (thyla_tap_open(&tile->m_tap, 960, 640)) {
            fputs("boosty: there is no display here to open a window on\n", stderr);
            return nullptr;
        }
        tile->startReader();
        // Not at once: the client does not have its screen yet.
        RunLoop::mainSingleton().dispatch([tile] { tile->pictureIsBack(tile->picture(), true); });
        return tile;
    }

    void show(const Vector<IntRect>& changed)
    {
        ASSERT(m_isPictureOut);
        m_isPictureOut = false;
        Vector<ThylaRect> rects;
        for (auto& rect : changed)
            rects.append({ static_cast<uint32_t>(rect.x()), static_cast<uint32_t>(rect.y()), static_cast<uint32_t>(rect.width()), static_cast<uint32_t>(rect.height()) });
        // More than one request carries: the whole picture.
        static constexpr size_t most = 64;
        if (rects.size() > most)
            rects.clear();
        m_queue->dispatch([protectedThis = Ref { *this }, rects = WTF::move(rects)] {
            if (thyla_tap_present(&protectedThis->m_tap, rects.span().data(), rects.size()))
                return protectedThis->surfaceFailed();
            protectedThis->returnPicture(false);
        });
    }

    void setTitle(const String& title)
    {
        m_title = title.utf8();
        m_queue->dispatch([protectedThis = Ref { *this }, title = m_title.isolatedCopy()] {
            thyla_tap_title(&protectedThis->m_tap, title.data());
        });
    }

    void close()
    {
        m_client = nullptr;
        // Then the queue waits for a compositor, and the program's end takes what is left.
        if (m_isLost)
            return;
        // The reader waits in the compositor, and only the end of the surface calls it back. A compositor that does not answer keeps nobody here: the
        // engine still has to be ended.
        static constexpr Seconds longest = 2_s;
        m_queue->dispatch([protectedThis = Ref { *this }] {
            thyla_tap_request_close(&protectedThis->m_tap);
        });
        if (!m_readerIsDone.waitFor(longest)) {
            fputs("boosty: the display does not answer\n", stderr);
            return;
        }
        m_reader->waitForCompletion();
        auto isClosed = Box<BinarySemaphore>::create();
        m_queue->dispatch([protectedThis = Ref { *this }, isClosed] {
            thyla_tap_close(&protectedThis->m_tap);
            isClosed->signal();
        });
        isClosed->waitFor(longest);
    }

private:
    struct Offer {
        uint32_t width { 0 };
        uint32_t height { 0 };
        uint16_t serial { 0 };
    };

    explicit Tile(ScreenClient& client)
        : m_client(&client)
        , m_queue(WorkQueue::create("Boosty: tile"_s))
    {
        memset(&m_tap, 0, sizeof(m_tap));
    }

    // On the queue or while it has nothing to do.
    Picture picture() { return { thyla_tap_pixels(&m_tap), { static_cast<int>(m_tap.w), static_cast<int>(m_tap.h) } }; }

    void returnPicture(bool isNew)
    {
        RunLoop::mainSingleton().dispatch([protectedThis = Ref { *this }, picture = picture(), isNew] {
            protectedThis->pictureIsBack(picture, isNew);
        });
    }

    void pictureIsBack(Picture picture, bool isNew)
    {
        if (!m_client || m_isLost)
            return;
        m_picture = picture;
        m_isTakingOffer = false;
        isNew |= std::exchange(m_isStale, false);
        if (auto offer = std::exchange(m_offer, { }); offer.width) {
            m_isTakingOffer = true;
            m_queue->dispatch([protectedThis = Ref { *this }, offer, isNew] {
                // -2: a newer offer has taken this one's place and is on its way.
                int result = thyla_tap_reweave(&protectedThis->m_tap, offer.width, offer.height, offer.serial);
                if (result == -1)
                    return protectedThis->surfaceFailed();
                protectedThis->returnPicture(isNew || !result);
            });
            return;
        }
        m_isPictureOut = true;
        m_client->pictureIsHere(picture, isNew);
    }

    void takePicture()
    {
        if (std::exchange(m_isPictureOut, false))
            m_client->pictureIsHere({ }, false);
    }

    // On the queue. The compositor may have taken the new size and the pixels for it are not here, or it refuses a picture: this surface shows nothing any
    // more, and nobody else says so.
    void surfaceFailed()
    {
        static constexpr Seconds longAgo = 10_s;
        auto now = MonotonicTime::now();
        m_failures = now - std::exchange(m_lastFailure, now) > longAgo ? 1 : m_failures + 1;
        // Whoever closes the window or dies ends the reader too, and then all is said. That may be under way.
        static constexpr Seconds pause = 250_ms;
        RunLoop::mainSingleton().dispatch([protectedThis = Ref { *this }, failures = m_failures, surface = m_opened] {
            RunLoop::mainSingleton().dispatchAfter(pause, [protectedThis, failures, surface] {
                if (!protectedThis->m_client || protectedThis->m_isLost || protectedThis->m_surface != surface)
                    return;
                static constexpr unsigned most = 3;
                if (failures > most) {
                    fputs("boosty: the display does not take the window's picture\n", stderr);
                    return protectedThis->m_client->screenIsGone();
                }
                protectedThis->m_isGivenUp = true;
                protectedThis->m_queue->dispatch([protectedThis] {
                    thyla_tap_request_close(&protectedThis->m_tap);
                });
            });
        });
    }

    void startReader()
    {
        m_reader = Thread::create("Boosty: events"_s, [protectedThis = Ref { *this }] {
            std::array<ThylaEvent, 32> events;
            int count;
            while (true) {
                count = thyla_tap_read_events(&protectedThis->m_tap, events.data(), events.size());
                if (count == -EINTR || count == -EAGAIN)
                    continue;
                if (count <= 0)
                    break;
                RunLoop::mainSingleton().dispatch([protectedThis, when = MonotonicTime::now(), list = Vector<ThylaEvent> { std::span { events }.first(count) }] {
                    for (auto& event : list)
                        protectedThis->handle(event, when);
                });
            }
            RunLoop::mainSingleton().dispatch([protectedThis, isEnded = !count] {
                bool isGivenUp = std::exchange(protectedThis->m_isGivenUp, false);
                if (isEnded && !isGivenUp && protectedThis->m_client) {
                    // No picture is asked for any more, and none that is late counts.
                    protectedThis->m_isLost = true;
                    protectedThis->m_client->screenIsGone();
                } else
                    protectedThis->returnToCompositor();
            });
            protectedThis->m_readerIsDone.signal();
        });
    }

    // The compositor has died, or the surface is of no use. The pages are here and lose nothing, if a new one takes the window.
    void returnToCompositor()
    {
        if (!m_client)
            return;
        // Its pixels go with the surface.
        takePicture();
        m_isLost = true;
        m_offer = { };
        m_isStale = false;
        // Nobody will say any more that something goes up.
        Event event;
        event.kind = Event::Kind::AllUp;
        m_client->handle(event);
        event.kind = Event::Kind::Focus;
        m_client->handle(event);
        m_reader->waitForCompletion();
        m_readerIsDone.wait();
        m_queue->dispatch([protectedThis = Ref { *this }, title = m_title.isolatedCopy()] {
            auto& tap = protectedThis->m_tap;
            auto width = tap.w, height = tap.h;
            thyla_tap_close(&tap);
            bool isBack = !thyla_tap_open_within(&tap, width, height, THYLA_TAP_RETURN_MS);
            if (isBack && !title.isNull())
                thyla_tap_title(&tap, title.data());
            RunLoop::mainSingleton().dispatch([protectedThis, isBack, surface = ++protectedThis->m_opened] {
                if (!protectedThis->m_client)
                    return;
                if (!isBack)
                    return protectedThis->m_client->screenIsGone();
                protectedThis->m_isLost = false;
                protectedThis->m_surface = surface;
                protectedThis->startReader();
                protectedThis->pictureIsBack(protectedThis->picture(), true);
            });
        });
    }

    static unsigned modifiers(const ThylaEvent& event)
    {
        return event.mods & (Modifier::Shift | Modifier::Control | Modifier::Alt | Modifier::Super);
    }

    static IntPoint position(const ThylaEvent& event)
    {
        return { static_cast<int>(event.value >> 16), static_cast<int>(event.value & 0xFFFF) };
    }

    void handle(const ThylaEvent& record, MonotonicTime when)
    {
        if (!m_client)
            return;
        Event event;
        event.when = when;
        event.modifiers = modifiers(record);
        event.position = m_position;
        switch (record.kind) {
        case THYLA_TEV_KEY:
            event.kind = Event::Kind::Key;
            event.place = record.code;
            event.character = record.rune;
            event.isDown = record.value;
            event.isRepeat = record.value == 2;
            break;
        case THYLA_TEV_PTR_MOVE:
            event.kind = Event::Kind::PointerMove;
            event.position = m_position = position(record);
            break;
        case THYLA_TEV_PTR_BTN: {
            static constexpr std::array buttons { Event::Button::Left, Event::Button::Right, Event::Button::Middle, Event::Button::Back, Event::Button::Forward };
            static constexpr unsigned first = 0x110;
            if (record.code < first || record.code - first >= buttons.size())
                return;
            event.kind = Event::Kind::PointerButton;
            event.button = buttons[record.code - first];
            event.isDown = record.value;
            break;
        }
        case THYLA_TEV_SCROLL:
            event.kind = Event::Kind::Wheel;
            event.notches = std::clamp(static_cast<int32_t>(record.value), -100, 100);
            break;
        case THYLA_TEV_FOCUS:
            event.kind = Event::Kind::Focus;
            event.isDown = record.value;
            break;
        case THYLA_TEV_CONFIGURE:
            return configure(record);
        case THYLA_TEV_CLOSE:
            return m_client->closeWasAsked();
        default:
            return;
        }
        m_client->handle(event);
    }

    void configure(const ThylaEvent& record)
    {
        auto size = position(record);
        // While another size is on its way the picture has not the one that the compositor knows, and this is an offer like any other.
        if (!m_offer.width && !m_isTakingOffer && IntSize { size.x(), size.y() } == m_picture.size) {
            // The compositor has lost the picture and asks for all of it again.
            if (m_isPictureOut)
                m_client->pictureIsHere(m_picture, true);
            else
                m_isStale = true;
            return;
        }
        m_offer = { static_cast<uint32_t>(size.x()), static_cast<uint32_t>(size.y()), record.code };
        if (m_isPictureOut) {
            takePicture();
            pictureIsBack(m_picture, false);
        }
    }

    ScreenClient* m_client;
    const Ref<WorkQueue> m_queue;
    RefPtr<Thread> m_reader;
    BinarySemaphore m_readerIsDone;
    ThylaTap m_tap;
    Picture m_picture;
    IntPoint m_position;
    CString m_title;
    bool m_isPictureOut { false };
    bool m_isStale { false };
    bool m_isLost { false };
    bool m_isTakingOffer { false };
    bool m_isGivenUp { false };
    // The queue's: pictures and sizes that went wrong one soon after the other.
    unsigned m_failures { 0 };
    // The surface that the queue has, and the one that the window is on: what is said of one is not true of the next.
    unsigned m_opened { 0 };
    unsigned m_surface { 0 };
    MonotonicTime m_lastFailure;
    Offer m_offer;
};

class TileScreen final : public Screen {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(TileScreen);
public:
    explicit TileScreen(Ref<Tile>&& tile)
        : m_tile(WTF::move(tile))
    {
    }

    ~TileScreen() final { m_tile->close(); }

private:
    void show(const Vector<IntRect>& changed) final { m_tile->show(changed); }
    void setTitle(const String& title) final { m_tile->setTitle(title); }
    // The desktop's needs a way there that a program with a tile of its own does not get yet.
    Clipboard& clipboard() final { return m_clipboard; }

    OwnClipboard m_clipboard;

    const Ref<Tile> m_tile;
};

std::unique_ptr<Screen> Screen::open(ScreenClient& client)
{
    RefPtr tile = Tile::open(client);
    return tile ? makeUnique<TileScreen>(tile.releaseNonNull()) : nullptr;
}

} // namespace Boosty
