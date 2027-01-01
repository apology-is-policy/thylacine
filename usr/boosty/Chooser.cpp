#include "config.h"
#include "Chooser.h"

#include "Downloads.h"
#include "Tab.h"
#include <WebKit/WKFilesThylacine.h>
#include <algorithm>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wtf/CryptographicallyRandomNumber.h>
#include <wtf/RunLoop.h>
#include <wtf/SafeStrerror.h>
#include <wtf/text/StringView.h>
#include <wtf/text/MakeString.h>
#include <wtf/unix/UnixFileDescriptor.h>

namespace Boosty {

Chooser::Chooser(Function<void()>&& changed)
    : m_changed(WTF::move(changed))
    , m_shared(adoptRef(*new Shared))
    , m_looks(WorkQueue::create("Boosty: what lies there"_s))
    , m_gives(WorkQueue::create("Boosty: copies for pages"_s))
{
}

Chooser::~Chooser()
{
    m_shared->isOver = true;
    m_gives->dispatch([shared = m_shared] {
        for (auto& copy : shared->copies) {
            unlink(copy.data());
            auto path = String::fromUTF8(copy.span());
            rmdir(path.left(path.reverseFind('/')).utf8().data());
        }
    });
}

String Chooser::pathOf(const String& words)
{
    if (words.startsWith('/'))
        return words;
    auto* home = getenv("HOME");
    if (!home || *home != '/')
        return { };
    if (words == "~"_s)
        return String::fromUTF8(home);
    return makeString(String::fromUTF8(home), '/', words.startsWith("~/"_s) ? words.substring(2) : words);
}

String Chooser::with(const String& words, const Offer& offer)
{
    auto end = words.reverseFind('/');
    return makeString(end == notFound ? String { } : words.left(end + 1), offer.name, offer.isDirectory ? "/"_s : ""_s);
}

void Chooser::begin(const String& words)
{
    m_offers = { };
    m_more = 0;
    ++m_version;
    look(words);
}

void Chooser::look(const String& words)
{
    auto number = ++m_shared->latest;
    auto end = words.reverseFind('/');
    auto directory = pathOf(end == notFound ? "~/"_str : words.left(end + 1));
    auto begin = end == notFound ? words : words.substring(end + 1);
    m_looks->dispatch([weakThis = WeakPtr { *this }, shared = m_shared, number, directory = directory.isolatedCopy(), begin = begin.isolatedCopy()]() mutable {
        // The user has written on meanwhile.
        if (shared->latest != number || shared->isOver)
            return;
        static constexpr size_t mostRead = 10000;
        Vector<Offer> found;
        if (auto* stream = directory.isNull() ? nullptr : opendir(directory.utf8().data())) {
            for (size_t i = 0; i < mostRead; ++i) {
                auto* entry = readdir(stream);
                if (!entry || shared->latest != number)
                    break;
                auto name = String::fromUTF8(entry->d_name);
                // What cannot be written cannot be chosen, and what is hidden is named by its first point.
                if (name.isEmpty() || name == "."_s || name == ".."_s || (name.startsWith('.') && !begin.startsWith('.')) || !name.startsWithIgnoringASCIICase(begin))
                    continue;
                bool isDirectory = entry->d_type == DT_DIR;
                if (struct stat is; entry->d_type == DT_UNKNOWN || entry->d_type == DT_LNK)
                    isDirectory = !fstatat(dirfd(stream), entry->d_name, &is, 0) && S_ISDIR(is.st_mode);
                found.append({ name, isDirectory });
            }
            closedir(stream);
        }
        std::ranges::sort(found, [](auto& a, auto& b) { return codePointCompareLessThan(a.name, b.name); });
        size_t more = found.size() > mostOffers ? found.size() - mostOffers : 0;
        found.shrink(found.size() - more);
        for (auto& offer : found)
            offer.name = WTF::move(offer.name).isolatedCopy();
        RunLoop::mainSingleton().dispatch([weakThis = WTF::move(weakThis), number, found = WTF::move(found), more]() mutable {
            if (!weakThis || weakThis->m_shared->latest != number)
                return;
            weakThis->m_offers = WTF::move(found);
            weakThis->m_more = more;
            ++weakThis->m_version;
            weakThis->m_changed();
        });
    });
}

static String wordsOf(int error)
{
    switch (error) {
    case ENOENT:
    case ENOTDIR:
        return "There is no such file."_s;
    case EACCES:
    case EPERM:
        return "You may not read this file."_s;
    }
    return makeString("Boosty cannot give this file: "_s, String::fromUTF8(safeStrerror(error).data()), '.');
}

void Chooser::give(const String& words, Function<void(Given&&)>&& done)
{
    ++m_copies;
    auto place = makeString(toString(adoptWK(WKFilesCopyDirectory()).get()), "/give-"_s, cryptographicallyRandomNumber<uint64_t>(), '-', cryptographicallyRandomNumber<uint64_t>());
    m_gives->dispatch([weakThis = WeakPtr { *this }, shared = m_shared, path = pathOf(words).isolatedCopy(), place = place.isolatedCopy(), done = WTF::move(done)]() mutable {
        auto copyIt = [&]() -> Given {
            if (path.isNull())
                return { { }, "There is no such file."_s };
            // It may be a pipe that nobody writes to.
            UnixFileDescriptor file { open(path.utf8().data(), O_RDONLY | O_NONBLOCK | O_CLOEXEC), UnixFileDescriptor::Adopt };
            struct stat is;
            if (!file || fstat(file.value(), &is))
                return { { }, wordsOf(errno) };
            if (S_ISDIR(is.st_mode))
                return { { }, "This is a directory."_s };
            if (!S_ISREG(is.st_mode))
                return { { }, "Boosty gives files only."_s };
            auto name = path.substring(path.reverseFind('/') + 1);
            auto target = makeString(place, '/', name).utf8();
            if (mkdir(place.utf8().data(), 0700))
                return { { }, wordsOf(errno) };
            UnixFileDescriptor there { open(target.data(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600), UnixFileDescriptor::Adopt };
            bool created = !!there;
            if (!created || is.st_size < 0 || !copyAndClose(file.value(), there.release(), is.st_size, shared->isOver, CopyOf::ChosenFile)) {
                int error = is.st_size < 0 ? EIO : errno;
                if (created)
                    unlink(target.data());
                rmdir(place.utf8().data());
                if (error == ENOSPC || error == EDQUOT)
                    return { { }, "Boosty cannot make a copy for the page: there was no room for it."_s };
                return { { }, makeString("Boosty cannot make a copy for the page: "_s, String::fromUTF8(safeStrerror(error).data()), '.') };
            }
            shared->copies.append(target);
            return { makeString(place.substring(place.reverseFind('/')), '/', name), { } };
        };
        auto given = copyIt();
        RunLoop::mainSingleton().dispatch([weakThis = WTF::move(weakThis), given = Given { WTF::move(given.path).isolatedCopy(), WTF::move(given.trouble).isolatedCopy() }, done = WTF::move(done)]() mutable {
            if (!weakThis)
                return;
            --weakThis->m_copies;
            if (!given.path.isNull())
                given.path = makeString(toString(adoptWK(WKFilesCopyDirectoryOfPages()).get()), given.path);
            done(WTF::move(given));
        });
    });
}

} // namespace Boosty
