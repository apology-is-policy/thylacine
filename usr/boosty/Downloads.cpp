#include "config.h"
#include "Downloads.h"

#include "Address.h"
#include "Tab.h"
#include <WebKit/WKDownloadThylacine.h>
#include <WebKit/WKErrorRef.h>
#include <WebKit/WKURL.h>
#include <WebKit/WKURLRequest.h>
#include <algorithm>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mutex>
#include <stdlib.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unicode/uchar.h>
#include <unistd.h>
#include <utility>
#include <wtf/CryptographicallyRandomNumber.h>
#include <wtf/FileSystem.h>
#include <wtf/Scope.h>
#include <wtf/Threading.h>
#include <wtf/RunLoop.h>
#include <wtf/SafeStrerror.h>
#include <wtf/text/CString.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/threads/BinarySemaphore.h>
#include <wtf/unix/UnixFileDescriptor.h>

namespace Boosty {

// A name in two parts, the second one its kind with the dot, or nothing.
static std::pair<String, String> partsOf(const String& name)
{
    static constexpr unsigned longestKind = 16;
    auto dot = name.reverseFind('.');
    if (dot == notFound || !dot || name.length() - dot > longestKind)
        return { name, emptyString() };
    return { name.left(dot), name.substring(dot) };
}

String fileNameFor(const String& words)
{
    StringBuilder clean;
    for (auto character : StringView { words }.codePoints()) {
        auto type = u_charType(character);
        if (character == '/' || character == '\\')
            clean.clear();
        else if (type == U_LINE_SEPARATOR || type == U_PARAGRAPH_SEPARATOR || type == U_CONTROL_CHAR)
            clean.append(' ');
        else if (type != U_FORMAT_CHAR && type != U_SURROGATE && type != U_UNASSIGNED && type != U_PRIVATE_USE_CHAR
            && !u_hasBinaryProperty(character, UCHAR_DEFAULT_IGNORABLE_CODE_POINT) && character != 0x2800) // letters that nobody sees
            clean.append(character);
    }
    // One that begins with a dot is hidden, and one that begins with a dash is an option to the next program that gets it.
    auto isSpace = [](char16_t character) {
        return isUnicodeCompatibleASCIIWhitespace(character) || u_charType(character) == U_SPACE_SEPARATOR;
    };
    auto isAtEdge = [&](char16_t character) {
        return isSpace(character) || character == '.' || character == '-';
    };
    auto name = clean.toString();
    unsigned begin = 0, end = name.length();
    while (begin < end && isAtEdge(name[begin]))
        ++begin;
    while (end > begin && (isSpace(name[end - 1]) || name[end - 1] == '.'))
        --end;
    name = name.substring(begin, end - begin);
    if (name.isEmpty())
        return "file"_s;
    // In bytes; what goes is the end of the first part.
    static constexpr size_t longest = 200;
    auto [stem, kind] = partsOf(name);
    while (stem.length() > 1 && stem.utf8().length() + kind.utf8().length() > longest) {
        auto length = stem.length() - 1;
        stem = stem.left(U16_IS_TRAIL(stem[length]) && length > 1 ? length - 1 : length);
    }
    return makeString(stem, kind);
}

static String sizeFor(uint64_t bytes)
{
    if (bytes == 1)
        return "1 byte"_s;
    if (bytes < 1000)
        return makeString(bytes, " bytes"_s);
    if (bytes < 1000 * 1000)
        return makeString(bytes / 1000, " kB"_s);
    bool isLarge = bytes >= 1000 * 1000 * 1000;
    auto tenths = bytes / (isLarge ? 100 * 1000 * 1000 : 100 * 1000);
    return makeString(tenths / 10, '.', tenths % 10, isLarge ? " GB"_s : " MB"_s);
}

// Only names generated below. A user's other dotfiles do not belong to the browser.
static bool isCopyName(std::string_view name)
{
    static constexpr std::string_view prefix = ".boosty-";
    if (!name.starts_with(prefix))
        return false;
    name.remove_prefix(prefix.size());
    return !name.empty() && name.size() <= 20 && name.find_first_not_of("0123456789") == std::string_view::npos;
}

static bool sameFile(const char* path, const struct stat& file)
{
    struct stat now;
    return !lstat(path, &now) && S_ISREG(now.st_mode)
        && now.st_dev == file.st_dev && now.st_ino == file.st_ino;
}

static void clearOldCopies(const CString& directory)
{
    // ENOLCK can be temporary or local to the other browser. Even if
    // we get a lock here, a growing copy must have time to finish.
    auto now = time(nullptr);
    static constexpr time_t grace = 10 * 60;
    if (now < grace)
        return;
    auto cutoff = now - grace;
    UnixFileDescriptor fd { open(directory.data(), O_RDONLY | O_DIRECTORY | O_CLOEXEC), UnixFileDescriptor::Adopt };
    if (!fd)
        return;
    auto* stream = fdopendir(fd.value());
    if (!stream)
        return;
    (void)fd.release(); // closedir now owns it
    auto done = makeScopeExit([&] { closedir(stream); });
    while (auto* entry = readdir(stream)) {
        if (!isCopyName(entry->d_name))
            continue;
        auto path = std::string(directory.data()) + '/' + entry->d_name;
        struct stat before;
        if (lstat(path.c_str(), &before) || !S_ISREG(before.st_mode) || before.st_uid != getuid() || before.st_mtime >= cutoff)
            continue;
        UnixFileDescriptor file { open(path.c_str(), O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC), UnixFileDescriptor::Adopt };
        struct stat locked;
        if (file && !flock(file.value(), LOCK_EX | LOCK_NB) && !fstat(file.value(), &locked)
            && locked.st_mtime < cutoff && locked.st_uid == getuid() && locked.st_dev == before.st_dev && locked.st_ino == before.st_ino && sameFile(path.c_str(), locked))
            unlink(path.c_str());
    }
}

// One serial queue, at most one copy. Never hold the lock over a call to a file server.
// The queue and cleanup thread can outlive Downloads. Each holds this record until it is done.
struct Downloads::Copies {
    std::atomic<bool> isOver { false };
    bool cleaned { false }; // queue only
    std::mutex lock;
    std::string path;
    struct stat identity { };

    void discard()
    {
        std::string name;
        struct stat file;
        {
            std::lock_guard locker { lock };
            name = std::exchange(path, { });
            file = identity;
        }
        if (!name.empty() && sameFile(name.c_str(), file))
            unlink(name.c_str());
    }
};

Downloads::Downloads(Function<void(uint64_t, const String&)>&& changed)
    : m_changed(WTF::move(changed))
    , m_queue(WorkQueue::create("Boosty: files that are complete"_s))
    , m_copies(Box<Copies>::create())
{
}

Downloads::~Downloads()
{
    for (auto& file : m_files) {
        if (!file->download)
            continue;
        WKDownloadSetTaker(file->download.get(), nullptr);
        WKDownloadEnd(file->download.get());
    }
    // Give the queue time to finish a move or discard a partial copy.
    static constexpr Seconds longest = 2_s;
    m_copies->isOver = true;
    auto isDone = Box<BinarySemaphore>::create();
    m_queue->dispatch([isDone] {
        isDone->signal();
    });
    if (isDone->waitFor(longest))
        return;

    // Looking up the file or removing it may block on the same server.
    // The next run can still collect it if neither thread gets an answer.
    auto cleaned = Box<BinarySemaphore>::create();
    Thread::create("Boosty: discard copy"_s, [copies = m_copies, cleaned] {
        copies->discard();
        cleaned->signal();
    })->detach();
    cleaned->waitFor(500_ms);
}

size_t Downloads::lines() const
{
    return std::ranges::count_if(m_files, [](auto& file) { return file->stage != Stage::Asked; });
}

size_t Downloads::onTheirWay() const
{
    return std::ranges::count_if(m_files, [](auto& file) { return file->stage == Stage::Comes || file->stage == Stage::Moves; });
}

auto Downloads::find(uint64_t number) const -> File*
{
    auto found = std::ranges::find_if(m_files, [&](auto& file) { return file->number == number; });
    return found == m_files.end() ? nullptr : found->get();
}

void Downloads::forget(File& gone, const String& notice)
{
    if (gone.download)
        WKDownloadSetTaker(gone.download.get(), nullptr);
    auto tab = gone.tab;
    m_files.removeFirstMatching([&](auto& file) { return file.get() == &gone; });
    m_changed(tab, notice);
}

void Downloads::cancel(File& file, const String& notice)
{
    auto download = std::exchange(file.download, nullptr);
    // End detaches the taker and answers any outstanding destination question.
    if (download)
        WKDownloadEnd(download.get());
    forget(file, notice);
}

auto Downloads::take(WKDownloadRef download, uint64_t tab, const Tab& source, Ask&& ask) -> Taken
{
    static constexpr size_t mostWaiting = 64;
    auto waiting = waitingFor(tab);
    auto earlier = waitingFromEarlierPages(tab);
    uint64_t visit = 0;
    bool late = !WKDownloadIsFromCurrentPage(download, &visit) || source.pageHasEnded();
    bool full = (late ? earlier : waiting - earlier) >= mostOfOnePage;
    // Eight open questions can all survive navigation. Never evict
    // an existing question to take a new request.
    if (full || waiting >= 2 * mostOfOnePage || m_files.size() - lines() >= mostWaiting) {
        // Both callbacks follow DidStart. Without a taker the engine refuses only when the server answers.
        WKDownloadEnd(download);
        if (full)
            return late ? Taken::EarlierFull : Taken::PageFull;
        return waiting >= 2 * mostOfOnePage ? Taken::TabFull : Taken::WindowFull;
    }
    auto record = makeUnique<File>(File { *this, ++m_lastNumber, tab, download, WTF::move(ask) });
    record->sourceTab = source.number();
    record->visit = visit;
    record->sparesTab = source.wasRecentlyVisible(record->requestedAt);
    if (late) {
        record->earlierPage = true;
        record->site = siteOf(toString(adoptWK(WKDownloadCopyPageURL(download)), longestShown + 1));
    }
    WKDownloadTaker taker { };
    taker.info = record.get();
    m_files.append(WTF::move(record));
    static constexpr auto fileOf = [](const void* info) -> File& {
        return *static_cast<File*>(const_cast<void*>(info));
    };
    taker.comes = [](WKDownloadRef, WKURLRef from, WKStringRef name, int64_t length, bool fromWorker, const void* info) {
        auto& file = fileOf(info);
        file.fromWorker = fromWorker;
        file.owner.comes(file, toString(adoptWK(WKURLCopyString(from)).get(), longestShown + 1), toString(name, longestShown), length);
    };
    taker.wrote = [](WKDownloadRef, uint64_t bytes, const void* info) {
        auto& file = fileOf(info);
        auto before = wordsFor(file);
        file.written += bytes;
        if (before != wordsFor(file))
            file.owner.m_changed(0, { });
    };
    taker.finished = [](WKDownloadRef, WKStringRef path, const void* info) {
        auto& file = fileOf(info);
        file.owner.isComplete(file, toString(path));
    };
    taker.failed = [](WKDownloadRef download, WKErrorRef error, const void* info) {
        auto& file = fileOf(info);
        static constexpr int notWritten = 23; // curl's number, which it does not change
        file.trouble = WKErrorGetErrorCode(error) == notWritten ? "Not saved: there was no room for it"_s : "Not saved: it broke off"_s;
        file.owner.isLost(file, WKDownloadGetWasUserInitiated(download));
    };
    WKDownloadSetTaker(download, &taker);
    return Taken::Yes;
}

size_t Downloads::waitingFor(uint64_t tab) const
{
    return std::ranges::count_if(m_files, [&](auto& file) { return file->tab == tab && file->stage == Stage::Asked; });
}

size_t Downloads::waitingFromEarlierPages(uint64_t tab) const
{
    return std::ranges::count_if(m_files, [&](auto& file) { return file->tab == tab && file->stage == Stage::Asked && file->earlierPage; });
}

bool Downloads::keepsAwake(uint64_t tab) const
{
    auto now = MonotonicTime::now();
    return std::ranges::any_of(m_files, [&](auto& file) {
        if (file->tab != tab)
            return false;
        // A worker can live in the page process. Once the user has said
        // Save, keep that process until its last byte reaches the writer.
        if (file->stage == Stage::Comes && file->fromWorker)
            return true;
        return file->stage == Stage::Asked && file->ask && file->sparesTab && now - file->requestedAt < 30_s;
    });
}

bool Downloads::File::sameGroup(const File& other) const
{
    if (tab != other.tab || earlierPage != other.earlierPage)
        return false;
    if (!earlierPage)
        return true;
    if (!site.isEmpty() || !other.site.isEmpty())
        return site == other.site;
    return sourceTab == other.sourceTab && visit == other.visit;
}

Vector<uint64_t> Downloads::silenceFiles(uint64_t tab, uint64_t number)
{
    Vector<uint64_t> marked;
    auto* answered = number ? find(number) : nullptr;
    if (number && (!answered || answered->tab != tab || answered->stage != Stage::Asked))
        return marked;
    for (auto& file : m_files) {
        if (file->tab != tab || file->stage != Stage::Asked)
            continue;
        if (answered ? !file->sameGroup(*answered) : file->earlierPage)
            continue;
        file->silenced = true;
        marked.append(file->number);
    }
    return marked;
}

bool Downloads::pageEnded(uint64_t tab, const String& site, bool makeRoom)
{
    for (auto& file : m_files) {
        if (file->tab == tab && file->stage == Stage::Asked && !file->earlierPage) {
            file->site = site;
            file->earlierPage = true;
        }
    }
    if (!makeRoom)
        return false;

    // Only unanswered servers can give way. Count all the waits of the
    // same website across visits. The files remain in request order even
    // on a change of tab. On a tie use the group's oldest remaining wait.
    bool displaced = false;
    while (waitingFromEarlierPages(tab) > mostOfOnePage) {
        File* victim = nullptr;
        size_t most = 0;
        uint64_t oldest = 0;
        for (auto& file : m_files) {
            if (file->tab != tab || file->stage != Stage::Asked || !file->earlierPage || !file->ask)
                continue;
            uint64_t first = file->number;
            size_t count = 0;
            for (auto& other : m_files) {
                if (other->stage == Stage::Asked && file->sameGroup(*other)) {
                    first = std::min(first, other->number);
                    ++count;
                }
            }
            if (!victim || count > most || (count == most && first < oldest)) {
                victim = file.get();
                most = count;
                oldest = first;
            }
        }
        if (!victim)
            break;
        cancel(*victim);
        displaced = true;
    }
    return displaced;
}

void Downloads::moveWaiting(uint64_t from, uint64_t to)
{
    for (auto& file : m_files) {
        if (file->tab == from && file->stage == Stage::Asked) {
            ASSERT(file->earlierPage);
            file->tab = to;
        }
    }
}

void Downloads::tabHasGone(uint64_t tab)
{
    for (;;) {
        auto place = m_files.findIf([&](auto& file) { return file->tab == tab && file->stage == Stage::Asked; });
        if (place == notFound)
            return;
        cancel(*m_files[place]);
    }
}

void Downloads::isLost(File& file, bool isUsersWish)
{
    bool wasAskedAbout = !file.ask;
    file.ask = nullptr;
    if (!wasAskedAbout && file.silenced)
        return forget(file);
    if (!wasAskedAbout && !isUsersWish)
        return forget(file, "A file did not come: its server broke off."_s);
    auto download = std::exchange(file.download, nullptr);
    if (!wasAskedAbout) {
        URL url { toString(adoptWK(WKURLRequestCopyURL(adoptWK(WKDownloadCopyRequest(download.get())).get())), longestShown) };
        file.name = fileNameFor(url.lastPathComponent().toString());
    }
    WKDownloadSetTaker(download.get(), nullptr);
    // While the question stands, the answer to it says what became of the file.
    if (file.stage == Stage::Asked && wasAskedAbout)
        return;
    if (file.stage == Stage::Asked)
        makeRoom();
    file.stage = Stage::Lost;
    m_changed(file.tab, { });
}

void Downloads::comes(File& file, const String& address, const String& name, int64_t length)
{
    auto ask = std::exchange(file.ask, nullptr);
    if (!ask)
        return;
    if (file.silenced)
        return cancel(file, "You wanted no more files from there, so this one is not saved."_s);
    if (length >= 0)
        file.length = length;
    file.name = fileNameFor(name);
    Question question { file.length ? makeString(" gives you a file of "_s, sizeFor(*file.length)) : " gives you a file"_str, { }, { }, { { "Save as"_s, file.name, false } }, "Save"_s, "Do not save"_s,
        false, [this, number = file.number](Answer&& answer) { answered(number, WTF::move(answer)); } };
    question.downloadNumber = file.number;
    ask(file.tab, !file.earlierPage, address, WTF::move(question));
}

void Downloads::answered(uint64_t number, Answer&& answer)
{
    auto* file = find(number);
    if (!file || file->stage != Stage::Asked)
        return;
    if (!answer.isYes)
        return cancel(*file);
    makeRoom();
    file->name = fileNameFor(answer.fields[0]);
    file->stage = file->download ? Stage::Comes : Stage::Lost;
    auto tab = file->tab;
    if (file->download)
        WKDownloadTake(file->download.get(), true);
    m_changed(tab, { });
}

// For one more line: what is over goes first, the oldest before the others.
void Downloads::makeRoom()
{
    while (lines() >= mostShown) {
        auto over = m_files.findIf([](auto& file) { return file->stage == Stage::Here || file->stage == Stage::Lost; });
        if (over == notFound)
            return;
        m_files.removeAt(over);
    }
}

void Downloads::isComplete(File& file, const String& path)
{
    file.stage = Stage::Moves;
    WKDownloadSetTaker(std::exchange(file.download, nullptr).get(), nullptr);
    m_changed(0, { });
    m_queue->dispatch([copies = m_copies, weak = WeakPtr { *this }, number = file.number, path = path.isolatedCopy(), name = file.name.isolatedCopy(), length = file.length.value_or(file.written)]() mutable {
        auto moved = move(path, name, length, *copies);
        if (!moved.trouble.isNull())
            unlink(path.utf8().data());
        RunLoop::mainSingleton().dispatch([weak = WTF::move(weak), number, name = WTF::move(moved.name).isolatedCopy(), trouble = WTF::move(moved.trouble).isolatedCopy()] {
            auto* file = weak ? weak->find(number) : nullptr;
            if (!file)
                return;
            file->stage = trouble.isNull() ? Stage::Here : Stage::Lost;
            file->name = name;
            file->trouble = trouble;
            weak->m_changed(0, { });
        });
    });
}

static bool copyBytes(int from, int to, uint64_t length, const std::atomic<bool>& isOver, CopyOf kind)
{
    bool untilEnd = kind == CopyOf::ChosenFile && !length;
    Vector<uint8_t> buffer(256 * 1024);
    while (!isOver) {
        size_t count = buffer.size();
        if (kind == CopyOf::ChosenFile && !untilEnd) {
            if (!length)
                return true;
            count = std::min<uint64_t>(length, count);
        }
        auto got = read(from, buffer.mutableSpan().data(), count);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0)
            return false;
        if (!untilEnd && ((!got && length) || static_cast<uint64_t>(got) > length)) {
            errno = EIO;
            return false;
        }
        if (!got)
            return true;
        if (!untilEnd)
            length -= got;
        for (auto left = buffer.span().first(got); !left.empty();) {
            auto put = write(to, left.data(), left.size());
            if (put < 0 && errno == EINTR)
                continue;
            if (!put)
                errno = EIO;
            if (put <= 0)
                return false;
            left = left.subspan(put);
        }
    }
    errno = ECANCELED;
    return false;
}

static bool syncWrites(int fd)
{
    while (fsync(fd)) {
        if (errno != EINTR)
            return false;
    }
    return true;
}

bool copyAndClose(int from, int to, uint64_t length, const std::atomic<bool>& isOver, CopyOf kind)
{
    int error = copyBytes(from, to, length, isOver, kind) && syncWrites(to) ? 0 : errno;
    // The descriptor may already have been reused after a failed close.
    if (close(to) && !error)
        error = errno;
    if (error)
        errno = error;
    return !error;
}

// Not on the main thread. The process that wrote the file reads what strangers send, so nothing is taken for granted of what lies there.
auto Downloads::move(const String& path, const String& name, uint64_t length, Copies& copies) -> Moved
{
    auto sentence = [](int error) -> String {
        if (error == ENOSPC || error == EDQUOT)
            return "Not saved: there was no room for it"_s;
        return makeString("Not saved: "_s, String::fromUTF8(safeStrerror(error).data()));
    };
    auto* home = getenv("HOME");
    if (!home || *home != '/')
        return { name, "Not saved: there is no home to save it in"_s };
    auto directory = makeString(String::fromUTF8(home), "/downloads"_s);
    if (mkdir(directory.utf8().data(), 0755) && errno != EEXIST)
        return { name, sentence(errno) };

    auto source = path.utf8();
    // Thylacine requires write authority for fsync, including before a rename.
    UnixFileDescriptor file { open(source.data(), O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC), UnixFileDescriptor::Adopt };
    struct stat is;
    if (!file || fstat(file.value(), &is) || !S_ISREG(is.st_mode))
        return { name, "Not saved: the engine handed over no file"_s };
    if (is.st_size < 0 || static_cast<uint64_t>(is.st_size) != length)
        return { name, "Not saved: it broke off"_s };
    if (!syncWrites(file.value()))
        return { name, sentence(errno) };

    struct stat homeDirectory;
    if (stat(directory.utf8().data(), &homeDirectory))
        return { name, sentence(errno) };
    bool mustCopy = is.st_dev != homeDirectory.st_dev;
    CString hidden;
    UnixFileDescriptor guard;
    auto removeCopy = makeScopeExit([&] {
        if (!hidden.isNull())
            copies.discard();
    });
    auto [stem, kind] = partsOf(name);
    static constexpr unsigned mostOfOneName = 1000;
    for (unsigned number = 1; number <= mostOfOneName; ++number) {
        if (mustCopy && hidden.isNull()) {
            if (!std::exchange(copies.cleaned, true))
                clearOldCopies(directory.utf8());
            if (copies.isOver)
                return { name, sentence(ECANCELED) };

            // Hold the lock through publication on a separate open file. The writer must
            // complete its own close before the visible name is reserved.
            // Another browser starting at this instant can lock and remove the
            // fresh name between create and flock. Try one more name in that case.
            for (unsigned attempt = 0; attempt < 2; ++attempt) {
                auto path = makeString(directory, "/.boosty-"_s, cryptographicallyRandomNumber<uint64_t>()).utf8();
                guard = UnixFileDescriptor { open(path.data(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644), UnixFileDescriptor::Adopt };
                if (!guard)
                    return { name, sentence(errno) };
                if (fstat(guard.value(), &is)) {
                    int error = errno;
                    unlink(path.data());
                    return { name, sentence(error) };
                }
                // Only a competing lock stops the copy. Never remove another
                // file if the freshly created name has since changed hands.
                if (flock(guard.value(), LOCK_EX | LOCK_NB) && (errno == EWOULDBLOCK || errno == EAGAIN)) {
                    int error = errno;
                    if (sameFile(path.data(), is))
                        unlink(path.data());
                    if (!attempt)
                        continue;
                    return { name, sentence(error) };
                }
                if (sameFile(path.data(), is)) {
                    hidden = WTF::move(path);
                    break;
                }
            }
            if (hidden.isNull())
                return { name, sentence(EIO) };
            {
                std::lock_guard locker { copies.lock };
                copies.identity = is;
                copies.path = hidden.data();
            }
            if (copies.isOver)
                return { name, sentence(ECANCELED) };
            UnixFileDescriptor copy { open(hidden.data(), O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC), UnixFileDescriptor::Adopt };
            struct stat writer;
            if (!copy || fstat(copy.value(), &writer))
                return { name, sentence(errno) };
            if (writer.st_dev != is.st_dev || writer.st_ino != is.st_ino)
                return { name, sentence(EIO) };
            if (!copyAndClose(file.value(), copy.release(), length, copies.isOver))
                return { name, sentence(errno) };
        }
        if (mustCopy && (copies.isOver || !sameFile(hidden.data(), is)))
            return { name, sentence(EIO) };
        auto free = number == 1 ? name : makeString(stem, " ("_s, number, ')', kind);
        auto target = makeString(directory, '/', free).utf8();
        UnixFileDescriptor place { open(target.data(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644), UnixFileDescriptor::Adopt };
        if (!place && errno == EEXIST)
            continue;
        if (!place)
            return { name, sentence(errno) };
        auto removeTarget = [&](const String& trouble) -> Moved {
            if (unlink(target.data()) && errno != ENOENT)
                return { free, "Check ~/downloads: Boosty could not remove this file after an error"_s };
            return { name, trouble };
        };
        if (close(place.release()))
            return removeTarget(sentence(errno));
        if (rename(mustCopy ? hidden.data() : source.data(), target.data())) {
            int error = errno;
            if (mustCopy)
                return removeTarget(sentence(error));
            if (unlink(target.data()) && errno != ENOENT)
                return { free, "Check ~/downloads: Boosty could not remove this file after an error"_s };
            // Different mounts can have the same device number. Retry this name with a local copy.
            mustCopy = true;
            --number;
            continue;
        }
        if (mustCopy) {
            std::lock_guard locker { copies.lock };
            copies.path.clear();
            hidden = { };
        }
        struct stat there;
        if (lstat(target.data(), &there) || there.st_dev != is.st_dev || there.st_ino != is.st_ino
            || there.st_size < 0 || static_cast<uint64_t>(there.st_size) != length) {
            return removeTarget("Not saved: the engine handed over no file"_s);
        }
        if (mustCopy) {
            if (close(guard.release()))
                return removeTarget(sentence(errno));
            unlink(source.data());
        } else {
            // What comes from outside is no program before its user says so.
            fchmod(file.value(), 0644);
            if (close(file.release()))
                return removeTarget(sentence(errno));
        }
        return { free, { } };
    }
    return { name, "Not saved: too many files have this name"_s };
}

auto Downloads::shown() const -> Vector<File*>
{
    Vector<File*> shown;
    for (size_t i = m_files.size(); i-- && shown.size() < mostShown;) {
        if (m_files[i]->stage != Stage::Asked)
            shown.append(m_files[i].get());
    }
    shown.reverse();
    return shown;
}

String Downloads::wordsFor(const File& file)
{
    switch (file.stage) {
    case Stage::Asked:
        return emptyString();
    case Stage::Comes:
        return file.length ? makeString(sizeFor(file.written), " of "_s, sizeFor(*file.length)) : makeString(sizeFor(file.written), " so far"_s);
    case Stage::Moves:
        return "all here"_s;
    case Stage::Here:
        return "in ~/downloads"_s;
    case Stage::Lost:
        return file.trouble;
    }
    return emptyString();
}

IntRect Downloads::placeIn(const IntRect& room)
{
    int rows = shown().size() + (lines() > mostShown);
    if (!rows) {
        m_painted = emptyString();
        m_signs.clear();
        return m_rect = { };
    }
    int height = std::min(rows * rowHeight + 2, std::max(room.height(), 0)), width = std::clamp(room.width() - 16, 0, widest);
    return m_rect = { room.x() + 8, std::max(room.maxY() - 8 - height, room.y()), width, height };
}

IntRect Downloads::rowRect(size_t row) const
{
    return { m_rect.x() + 1, m_rect.y() + 1 + static_cast<int>(row) * rowHeight, std::max(m_rect.width() - 2, 0), rowHeight };
}

IntRect Downloads::signRect(size_t row) const
{
    auto rect = rowRect(row);
    return { rect.maxX() - 28, rect.y() + 1, 26, 26 };
}

uint64_t Downloads::fileAt(const IntPoint& point) const
{
    auto files = shown();
    for (size_t row = 0; row < files.size(); ++row) {
        if (signRect(row).contains(point))
            return files[row]->number;
    }
    return 0;
}

void Downloads::wasShown(const IntRect& box, const IntRect& finder, const IntRect& notice, const IntRect& menu)
{
    auto files = shown();
    Vector<PaintedSign> signs;
    auto now = MonotonicTime::now();
    for (size_t row = 0; row < files.size(); ++row) {
        if (files[row]->stage == Stage::Moves)
            continue;
        auto number = files[row]->number;
        auto rect = signRect(row);
        if (rect.intersects(box) || rect.intersects(finder) || rect.intersects(notice) || rect.intersects(menu))
            continue;
        auto before = m_signs.findIf([&](auto& sign) { return sign.number == number && sign.rect == rect; });
        signs.append({ number, rect, before == notFound ? now : m_signs[before].since });
    }
    m_signs = WTF::move(signs);
}

void Downloads::handlePress(const IntPoint& point, MonotonicTime when)
{
    auto files = shown();
    for (size_t row = 0; row < files.size(); ++row) {
        if (!signRect(row).contains(point))
            continue;
        auto& file = *files[row];
        // Layout can run ahead of paint, and a queued press can be older than either.
        auto before = m_signs.findIf([&](auto& sign) { return sign.number == file.number && sign.rect == signRect(row); });
        if (file.stage == Stage::Moves || before == notFound || when - m_signs[before].since < 500_ms)
            return;
        if (file.stage == Stage::Comes)
            return cancel(file);
        return forget(file);
    }
}

void Downloads::paint(Ink& ink, const Colors& colors)
{
    ink.fill(m_rect, colors.lifted);
    ink.frame(m_rect, colors.line);
    StringBuilder painted;
    auto files = shown();
    for (size_t row = 0; row < files.size(); ++row) {
        auto& file = *files[row];
        auto rect = rowRect(row);
        auto words = wordsFor(file);
        static constexpr int side = 10;
        int wide = std::min<int>(std::ceil(Ink::width(words, Type::Tab)), rect.width() / 2), right = signRect(row).x() - side;
        ink.text(file.name, { rect.x() + side, rect.y(), std::max(right - wide - side - rect.x() - side, 0), rect.height() }, Type::OpenTab, colors.ink);
        ink.text(words, { right - wide, rect.y(), wide, rect.height() }, Type::Tab, file.stage == Stage::Lost ? colors.warning : colors.quiet);
        if (file.stage != Stage::Moves)
            ink.sign(Ink::Sign::Stop, signRect(row), colors.quiet);
        painted.append(row ? "/"_s : ""_s, file.name, '|', words);
    }
    if (auto all = lines(); all > files.size()) {
        auto words = makeString("and "_s, all - files.size(), " more"_s);
        auto rect = rowRect(files.size());
        ink.text(words, { rect.x() + 10, rect.y(), std::max(rect.width() - 20, 0), rect.height() }, Type::Tab, colors.quiet);
        painted.append('/', words);
    }
    m_painted = painted.toString();
}

} // namespace Boosty
