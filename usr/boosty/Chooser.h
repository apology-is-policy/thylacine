// The files that the user gives to a page: what lies where they are writing, and the copy that the page gets. Where a file lies no page hears.
#pragma once

#include <atomic>
#include <memory>
#include <wtf/CheckedRef.h>
#include <wtf/FastMalloc.h>
#include <wtf/Function.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Vector.h>
#include <wtf/WeakPtr.h>
#include <wtf/WorkQueue.h>
#include <wtf/text/WTFString.h>

namespace Boosty {

class Chooser final : public CanMakeWeakPtr<Chooser>, public CanMakeCheckedPtr<Chooser> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Chooser);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(Chooser);
    WTF_MAKE_NONCOPYABLE(Chooser);
public:
    explicit Chooser(Function<void()>&& changed);
    // The copies go with it.
    ~Chooser();

    struct Offer {
        String name;
        bool isDirectory { false };
    };
    static constexpr size_t mostOffers = 8;

    // What begins like the last part of the words, in the directory that the rest of them names. A server may take its time with that.
    void look(const String& words);
    // For another question: what was found for the one before is not offered.
    void begin(const String& words);
    const Vector<Offer>& offers() const { return m_offers; }
    // Another number for other offers.
    unsigned version() const { return m_version; }
    size_t more() const { return m_more; }
    static String with(const String& words, const Offer&);

    struct Given {
        String path; // under which the engine finds the copy
        String trouble;
    };
    void give(const String& words, Function<void(Given&&)>&&);
    bool isCopying() const { return m_copies; }

    // "~/a" and "a" are in the home.
    static String pathOf(const String& words);

private:
    struct Shared : ThreadSafeRefCounted<Shared> {
        std::atomic<unsigned> latest { 0 };
        std::atomic<bool> isOver { false };
        Vector<CString> copies; // the queue of the copies only
    };

    Function<void()> m_changed;
    Ref<Shared> m_shared;
    Ref<WorkQueue> m_looks;
    Ref<WorkQueue> m_gives;
    Vector<Offer> m_offers;
    size_t m_more { 0 };
    unsigned m_version { 0 };
    unsigned m_copies { 0 };
};

} // namespace Boosty
