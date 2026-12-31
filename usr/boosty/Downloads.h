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

// What a file is called whatever its sender calls it: no place in the file system, nothing that is hidden and nothing that a reader cannot see.
String fileNameFor(const String&);

// All that is there, or errno says why not. Not for the main thread.
bool copy(int from, int to, const std::atomic<bool>& isOver);

class Downloads final : public CanMakeWeakPtr<Downloads>, public CanMakeCheckedPtr<Downloads> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Downloads);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(Downloads);
    WTF_MAKE_NONCOPYABLE(Downloads);
public:
    explicit Downloads(Function<void()>&& changed);
    // What is still on its way ends here.
    ~Downloads();

    // Where it is from, and a question that says what of it, without the name of who gives it.
    using Ask = Function<void(const String& address, Question&&)>;
    // For the tab with this number. False when too many wait already: then it is refused.
    bool take(WKDownloadRef, uint64_t tab, Ask&&);
    // Nobody is left to be asked about a file whose server has not answered yet.
    void tabHasGone(uint64_t);
    size_t onTheirWay() const;

    IntRect placeIn(const IntRect& room);
    IntRect rect() const { return m_rect; }
    void paint(Ink&, const Colors&);
    void handlePress(const IntPoint&);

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
        Stage stage { Stage::Asked };
        String name { };
        String trouble { };
        uint64_t written { 0 };
        std::optional<uint64_t> length;
    };
    struct Moved {
        String name;
        String trouble;
    };

    static constexpr size_t mostShown = 4, mostOfOneTab = 4;
    static constexpr int rowHeight = 28, widest = 560;

    static Moved move(const String& path, const String& name, const std::atomic<bool>& isOver);
    static String wordsFor(const File&);
    Vector<File*> shown() const;
    File* find(uint64_t number) const;
    size_t lines() const;
    void comes(File&, const String& address, const String& name, int64_t length);
    void isLost(File&, bool isUsersWish);
    void answered(uint64_t number, Answer&&);
    void isComplete(File&, const String& path);
    void forget(File&);
    void makeRoom();
    IntRect rowRect(size_t) const;
    IntRect signRect(size_t) const;

    Function<void()> m_changed;
    Vector<std::unique_ptr<File>> m_files;
    uint64_t m_lastNumber { 0 };
    // A file that has to be copied from one file system to another takes its time.
    const Ref<WorkQueue> m_queue;
    const Box<std::atomic<bool>> m_isOver { Box<std::atomic<bool>>::create(false) };
    String m_painted { emptyString() };
    IntRect m_rect;
};

} // namespace Boosty
