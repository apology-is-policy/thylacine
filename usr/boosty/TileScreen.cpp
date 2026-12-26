#include "config.h"
#include "Screen.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <thyla_tap.h>
#include <wtf/RunLoop.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Threading.h>
#include <wtf/WorkQueue.h>
#include <wtf/text/CString.h>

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
            thyla_tap_present(&protectedThis->m_tap, rects.span().data(), rects.size());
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
        // The reader waits in the compositor, and only the end of the surface calls it back.
        thyla_tap_request_close(&m_tap);
        m_reader->waitForCompletion();
        m_queue->dispatchSync([this] {
            thyla_tap_close(&m_tap);
        });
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
                // -2: a newer offer has taken this one's place and is on its way. -1: the surface is dead, and the reader hears of it.
                bool isTaken = !thyla_tap_reweave(&protectedThis->m_tap, offer.width, offer.height, offer.serial);
                protectedThis->returnPicture(isNew || isTaken);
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
                RunLoop::mainSingleton().dispatch([protectedThis, list = Vector<ThylaEvent> { std::span { events }.first(count) }] {
                    for (auto& event : list)
                        protectedThis->handle(event);
                });
            }
            RunLoop::mainSingleton().dispatch([protectedThis, isEnded = !count] {
                if (isEnded && protectedThis->m_client)
                    protectedThis->m_client->screenIsGone();
                else
                    protectedThis->returnToCompositor();
            });
        });
    }

    // The compositor has died. The pages are here and lose nothing, if a new one takes the window.
    void returnToCompositor()
    {
        if (!m_client)
            return;
        // Its pixels go with the surface.
        takePicture();
        m_isLost = true;
        m_reader->waitForCompletion();
        m_queue->dispatch([protectedThis = Ref { *this }, title = m_title.isolatedCopy()] {
            auto& tap = protectedThis->m_tap;
            auto width = tap.w, height = tap.h;
            thyla_tap_close(&tap);
            bool isBack = !thyla_tap_open_within(&tap, width, height, THYLA_TAP_RETURN_MS);
            if (isBack && !title.isNull())
                thyla_tap_title(&tap, title.data());
            RunLoop::mainSingleton().dispatch([protectedThis, isBack] {
                if (!protectedThis->m_client)
                    return;
                if (!isBack)
                    return protectedThis->m_client->screenIsGone();
                protectedThis->m_isLost = false;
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

    void handle(const ThylaEvent& record)
    {
        if (!m_client)
            return;
        Event event;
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
            event.notches = static_cast<int32_t>(record.value);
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
    ThylaTap m_tap;
    Picture m_picture;
    IntPoint m_position;
    CString m_title;
    bool m_isPictureOut { false };
    bool m_isStale { false };
    bool m_isLost { false };
    bool m_isTakingOffer { false };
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

    const Ref<Tile> m_tile;
};

std::unique_ptr<Screen> Screen::open(ScreenClient& client)
{
    RefPtr tile = Tile::open(client);
    return tile ? makeUnique<TileScreen>(tile.releaseNonNull()) : nullptr;
}

} // namespace Boosty
