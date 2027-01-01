// Files that the user saves: on their way they lie where the network's process writes, and when they are complete the browser moves them to ~/downloads,
// under a name that nothing had there. The lines at the bottom of the page tell of them.
#pragma once

#include "Colors.h"
#include "Ink.h"
#include "Screen.h"
#include "Sheet.h"
#include <WebKit/WKDownloadRef.h>
#include <WebKit/WKRetainPtr.h>
#include <atomic>
#include <memory>
#include <wtf/Box.h>
#include <wtf/CheckedRef.h>
#include <wtf/FastMalloc.h>
#include <wtf/Function.h>
#include <wtf/Vector.h>
#include <wtf/WeakPtr.h>
#include <wtf/WorkQueue.h>

namespace Boosty {

class Tab;

// What a file is called whatever its sender calls it: no place in the file system, nothing that is hidden and nothing that a reader cannot see.
String fileNameFor(const String&);

// A download must end at the stated length. A chosen file may grow during the copy, or
// report zero when its server produces the contents only as they are read.
enum class CopyOf : uint8_t { Download, ChosenFile };

// Borrows the source, consumes the destination. Success includes its flush and close.
bool copyAndClose(int from, int to, uint64_t length, const std::atomic<bool>& isOver, CopyOf kind = CopyOf::Download);

class Downloads final : public CanMakeWeakPtr<Downloads>, public CanMakeCheckedPtr<Downloads> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Downloads);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(Downloads);
    WTF_MAKE_NONCOPYABLE(Downloads);
public:
    // A tab number accompanies the end of a wait, with a notice if the
    // file has no line of its own and the user needs to hear what happened.
    explicit Downloads(Function<void(uint64_t tab, const String& notice)>&& changed);
    // What is still on its way ends here.
    ~Downloads();

    // Look up the current owner when the server answers. The sending page may be gone by then.
    using Ask = Function<void(uint64_t tab, bool samePage, const String& address, Question&&)>;
    enum class Taken : uint8_t { Yes, PageFull, EarlierFull, TabFull, WindowFull };
    Taken take(WKDownloadRef, uint64_t tab, const Tab& source, Ask&&);
    size_t waitingFor(uint64_t tab) const;
    size_t waitingFromEarlierPages(uint64_t tab) const;
    bool keepsAwake(uint64_t tab) const;
    bool canTakeEarlierFiles(uint64_t tab, size_t count) const { return waitingFromEarlierPages(tab) + count <= mostOfOnePage; }
    // True if an older server wait was displaced. Questions already put to the user keep their place.
    bool pageEnded(uint64_t tab, const String& site, bool makeRoom);
    // Zero selects the current page. Return the numbers of the files marked
    // so the tab can refuse any of their questions already on its list.
    Vector<uint64_t> silenceFiles(uint64_t tab, uint64_t number);
    void moveWaiting(uint64_t from, uint64_t to);
    void tabHasGone(uint64_t);
    size_t onTheirWay() const;

    IntRect placeIn(const IntRect& room);
    IntRect rect() const { return m_rect; }
    void paint(Ink&, const Colors&);
    uint64_t fileAt(const IntPoint&) const;
    void wasShown(const IntRect& box, const IntRect& finder, const IntRect& notice, const IntRect& menu);
    void handlePress(const IntPoint&, MonotonicTime);

    // For a test, as it was painted: "NAME|WHAT BECAME OF IT", a slash between two.
    const String& state() const { return m_painted; }

private:
    enum class Stage : uint8_t { Asked, Comes, Moves, Here, Lost };
    struct File {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(File);
        Downloads& owner;
        uint64_t number { 0 };
        uint64_t tab { 0 };
        WKRetainPtr<WKDownloadRef> download;
        Ask ask;
        // The owner can change. Identify a site-less visit by the original
        // tab and the engine's commit count, including a start that was late.
        uint64_t sourceTab { 0 };
        uint64_t visit { 0 };
        String site { };
        bool earlierPage { false };
        bool silenced { false };
        bool sparesTab { false };
        bool fromWorker { false };
        bool sameGroup(const File&) const;
        MonotonicTime requestedAt { MonotonicTime::now() };
        Stage stage { Stage::Asked };
        String name { };
        String trouble { };
        uint64_t written { 0 };
        std::optional<uint64_t> length { };
    };
    struct Moved {
        String name;
        String trouble;
    };

    static constexpr size_t mostShown = 4, mostOfOnePage = 4;
    static constexpr int rowHeight = 28, widest = 560;

    struct Copies;
    static Moved move(const String& path, const String& name, uint64_t length, Copies&);
    static String wordsFor(const File&);
    Vector<File*> shown() const;
    File* find(uint64_t number) const;
    size_t lines() const;
    void comes(File&, const String& address, const String& name, int64_t length);
    void isLost(File&, bool isUsersWish);
    void answered(uint64_t number, Answer&&);
    void isComplete(File&, const String& path);
    void cancel(File&, const String& notice = { });
    void forget(File&, const String& notice = { });
    void makeRoom();
    IntRect rowRect(size_t) const;
    IntRect signRect(size_t) const;

    Function<void(uint64_t, const String&)> m_changed;
    Vector<std::unique_ptr<File>> m_files;
    uint64_t m_lastNumber { 0 };
    // A file that has to be copied from one file system to another takes its time.
    const Ref<WorkQueue> m_queue;
    const Box<Copies> m_copies;
    struct PaintedSign {
        uint64_t number;
        IntRect rect;
        MonotonicTime since;
    };
    Vector<PaintedSign> m_signs;
    String m_painted { emptyString() };
    IntRect m_rect;
};

} // namespace Boosty
