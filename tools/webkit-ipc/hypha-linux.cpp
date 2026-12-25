// The kernel's side of a hypha for one Linux process: SOCK_SEQPACKET pairs, and offers in a table.
#include "config.h"
#include <wtf/thylacine/HyphaCalls.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

extern "C" int __real_socketpair(int, int, int, int*);
extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __real_writev(int, const struct iovec*, int);
extern "C" ssize_t __real_read(int, void*, size_t);
extern "C" int __real_close(int);
extern "C" void* __real_mmap(void*, size_t, int, int, int, off_t);

// How many of the next calls find no room, and what a claim or an offer then says. An empty read finds no message.
namespace IPC {
std::atomic<size_t> g_unsentLimitOfAll { 512 << 20 }; // As in the connection; our tests set less.
}
std::atomic<int> g_claimsToRefuse, g_offersToRefuse, g_pairsToRefuse, g_readsToRefuse, g_readsBeforeRefusal, g_emptyReadsToRefuse, g_refusedClaimError { EMFILE }, g_refusedOfferError { ENOMEM };
// How many claimed files this process may hold, and how many bytes in them.
std::atomic<size_t> g_mostClaimedFiles { SIZE_MAX }, g_mostClaimedBytes { SIZE_MAX };

namespace {
struct Offer {
    ino_t maker;
    std::vector<WTF::Hypha::OfferedFile> files; // their descriptors are ours
};
std::mutex tableLock;
std::map<ino_t, ino_t>& peers() { static auto* m = new std::map<ino_t, ino_t>; return *m; }
std::map<int64_t, Offer>& offers() { static auto* m = new std::map<int64_t, Offer>; return *m; }
std::set<int>& offered() { static auto* s = new std::set<int>; return *s; } // The descriptors that offers hold.
std::map<int, size_t>& claimed() { static auto* m = new std::map<int, size_t>; return *m; } // Those that a claim made and nobody has closed, and their sizes.
constexpr size_t mostOfferedFiles = 1024; // Of one end.
int64_t nextNumber = 1;

bool isRefused(std::atomic<int>& left)
{
    int n = left;
    while (n > 0 && !left.compare_exchange_weak(n, n - 1)) { }
    return n > 0;
}

ino_t inodeOf(int fd)
{
    struct stat s;
    return fstat(fd, &s) ? 0 : s.st_ino;
}

// An end inside an offer is open, but the maker of offers on it no longer has it.
bool isOpen(ino_t inode, bool isMaker = false)
{
    DIR* d = opendir("/proc/self/fd");
    bool found = false;
    while (auto* e = readdir(d)) {
        if (e->d_name[0] == '.' || (isMaker && offered().contains(atoi(e->d_name))))
            continue;
        if (inodeOf(atoi(e->d_name)) == inode) { found = true; break; }
    }
    closedir(d);
    return found;
}

void release(Offer& offer)
{
    for (auto& f : offer.files) {
        offered().erase(f.fileDescriptor);
        __real_close(f.fileDescriptor);
    }
}

bool mayWrite(int fd) { int m = fcntl(fd, F_GETFL); return m >= 0 && (m & O_ACCMODE) != O_RDONLY; }
}

size_t waitingFiles()
{
    std::lock_guard g { tableLock };
    return offered().size();
}

extern "C" int __wrap_socketpair(int domain, int type, int protocol, int* ends)
{
    if (isRefused(g_pairsToRefuse)) {
        errno = EMFILE;
        return -1;
    }
    int result = __real_socketpair(domain, type, protocol, ends);
    if (!result) {
        std::lock_guard g { tableLock };
        ino_t a = inodeOf(ends[0]), b = inodeOf(ends[1]);
        peers()[a] = b;
        peers()[b] = a;
    }
    return result;
}

// Linux tells an end once that the other closed with messages unread. A hypha says nothing of it.
template<typename Call> static ssize_t withoutReset(Call&& call)
{
    ssize_t result;
    do {
        result = call();
    } while (result == -1 && errno == ECONNRESET);
    return result;
}

extern "C" ssize_t __wrap_read(int fd, void* data, size_t size)
{
    struct stat s;
    int waiting;
    if ((g_readsToRefuse || g_emptyReadsToRefuse) && !fstat(fd, &s) && S_ISSOCK(s.st_mode)
        && !isRefused(g_readsBeforeRefusal) && (isRefused(g_readsToRefuse) || (!ioctl(fd, FIONREAD, &waiting) && !waiting && isRefused(g_emptyReadsToRefuse)))) {
        errno = ENOMEM;
        return -1;
    }
    return withoutReset([&] { return __real_read(fd, data, size); });
}

extern "C" ssize_t __wrap_writev(int fd, const struct iovec* parts, int count)
{
    return withoutReset([&] { return __real_writev(fd, parts, count); });
}

// A hypha takes no empty message, and a write of nothing asks for the right alone.
extern "C" ssize_t __wrap_write(int fd, const void* data, size_t size)
{
    if (size)
        return withoutReset([&] { return __real_write(fd, data, size); });
    if (mayWrite(fd))
        return 0;
    errno = EBADF;
    return -1;
}

// The kernel ends an offer when either end closes for the last time.
static void endOffersOfClosedEnds()
{
    std::lock_guard g { tableLock };
    while (!offers().empty()) {
        std::set<ino_t> open, held;
        DIR* d = opendir("/proc/self/fd");
        while (auto* e = readdir(d)) {
            if (e->d_name[0] == '.')
                continue;
            ino_t inode = inodeOf(atoi(e->d_name));
            open.insert(inode);
            if (!offered().contains(atoi(e->d_name)))
                held.insert(inode);
        }
        closedir(d);
        // An ended offer may have held the last descriptor of an end that others were offered on.
        if (!std::erase_if(offers(), [&](auto& entry) {
            ino_t maker = entry.second.maker;
            if (held.contains(maker) && open.contains(peers()[maker]))
                return false;
            release(entry.second);
            return true;
        }))
            break;
    }
}

extern "C" int __wrap_close(int fd)
{
    struct stat s;
    bool isEnd = !fstat(fd, &s) && S_ISSOCK(s.st_mode);
    {
        std::lock_guard g { tableLock };
        claimed().erase(fd);
    }
    int result = __real_close(fd);
    if (isEnd)
        endOffersOfClosedEnds();
    return result;
}

// A waterhole does not map past its last page, where Linux maps and then faults.
extern "C" void* __wrap_mmap(void* address, size_t length, int protection, int flags, int fd, off_t offset)
{
    struct stat s;
    if ((flags & MAP_SHARED) && fd >= 0 && !fstat(fd, &s) && offset + length > ((s.st_size + 4095ull) & ~4095ull)) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    return __real_mmap(address, length, protection, flags, fd, offset);
}

namespace WTF::Hypha {

int64_t create(uint64_t flags, size_t, int (&ends)[2])
{
    int type = SOCK_SEQPACKET | (flags & closeOnExec ? SOCK_CLOEXEC : 0);
    return socketpair(AF_UNIX, type, 0, ends) ? -errno : 0;
}

int64_t duplicateWithRights(int fd, uint32_t rights)
{
    if ((rights & RightWrite) && !mayWrite(fd))
        return -1;
    struct stat s;
    if (fstat(fd, &s))
        return -1;
    if (S_ISSOCK(s.st_mode) || (rights & RightWrite))
        return fcntl(fd, F_DUPFD_CLOEXEC, 0);
    return open(("/proc/self/fd/" + std::to_string(fd)).c_str(), O_RDONLY | O_CLOEXEC);
}

int64_t offer(int end, const OfferedFile* files, size_t count)
{
    if (!count || count > 256)
        return -EINVAL;
    if (isRefused(g_offersToRefuse))
        return -g_refusedOfferError;
    std::lock_guard g { tableLock };
    auto peer = peers().find(inodeOf(end));
    if (peer == peers().end())
        return -EBADF;
    if (!isOpen(peer->second))
        return -EPIPE;
    Offer o { inodeOf(end), { } };
    size_t waiting = 0;
    for (auto& entry : offers())
        waiting += entry.second.maker == o.maker ? entry.second.files.size() : 0;
    if (waiting + count > mostOfferedFiles)
        return -EAGAIN;
    for (size_t i = 0; i < count; ++i) {
        int fd = files[i].fileDescriptor;
        struct stat s;
        int64_t error = 0;
        if (fstat(fd, &s))
            error = -EBADF;
        else if (!S_ISSOCK(s.st_mode) && !S_ISREG(s.st_mode))
            error = -EOPNOTSUPP;
        else if ((files[i].rights & RightWrite) && !mayWrite(fd))
            error = -EACCES;
        if (error) {
            release(o);
            return error;
        }
        int duplicate = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        offered().insert(duplicate);
        o.files.push_back({ static_cast<uint32_t>(duplicate), files[i].rights });
    }
    offers().emplace(nextNumber, std::move(o));
    return nextNumber++;
}

static std::map<int64_t, Offer>::iterator findOffer(int end, int64_t number)
{
    auto it = offers().find(number);
    if (it == offers().end())
        return it;
    if (!isOpen(it->second.maker, true)) {
        release(it->second);
        offers().erase(it);
        return offers().end();
    }
    auto peer = peers().find(inodeOf(end));
    return peer != peers().end() && peer->second == it->second.maker ? it : offers().end();
}

static uint64_t sizeOf(const struct stat& s) { return S_ISSOCK(s.st_mode) ? 128 << 10 : s.st_size; }

int64_t claim(int end, int64_t number, ClaimedFile* files, size_t count)
{
    std::lock_guard g { tableLock };
    auto it = findOffer(end, number);
    if (it == offers().end())
        return -ENOENT;
    auto& o = it->second;
    if (o.files.size() != count)
        return -ERANGE;
    size_t bytes = 0;
    for (size_t i = 0; i < count; ++i) {
        struct stat s;
        fstat(o.files[i].fileDescriptor, &s);
        bytes += sizeOf(s);
        uint32_t kind = S_ISSOCK(s.st_mode) ? KindHypha : KindWaterhole;
        if (!(files[i].kinds & kind) || files[i].size < sizeOf(s) || (files[i].rights & ~o.files[i].rights) || files[i].fileDescriptor || files[i].reserved)
            return -EINVAL;
    }
    if (isRefused(g_claimsToRefuse))
        return -g_refusedClaimError;
    if (claimed().size() + count > g_mostClaimedFiles)
        return -EMFILE;
    for (auto& entry : claimed())
        bytes += entry.second;
    if (bytes > g_mostClaimedBytes)
        return -ENOMEM;
    for (size_t i = 0; i < count; ++i) {
        struct stat s;
        fstat(o.files[i].fileDescriptor, &s);
        files[i].size = sizeOf(s);
        files[i].fileDescriptor = duplicateWithRights(o.files[i].fileDescriptor, files[i].rights);
        claimed()[files[i].fileDescriptor] = files[i].size;
    }
    release(o);
    offers().erase(it);
    return 0;
}

int64_t dropOffer(int end, int64_t number)
{
    std::lock_guard g { tableLock };
    // The side that made the offer may drop it, and so may the side that it was made to.
    auto it = offers().find(number);
    if (it == offers().end() || inodeOf(end) != it->second.maker)
        it = findOffer(end, number);
    if (it == offers().end())
        return -ENOENT;
    release(it->second);
    offers().erase(it);
    return 0;
}

} // namespace WTF::Hypha
