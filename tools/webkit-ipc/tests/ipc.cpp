// What WebKit's own tests do not ask of a connection over a hypha.
#include "config.h"
#include <gtest/gtest.h>

#include "ArgumentCoders.h"
#include "Helpers/Test.h"
#include "IPCEvent.h"
#include "IPCTestUtilities.h"
#include "MessageFlags.h"
#include "WorkQueueMessageReceiver.h"
#include "StreamClientConnection.h"
#include "StreamConnectionWorkQueue.h"
#include "StreamServerConnection.h"
#include <WebCore/SharedMemory.h>
#include <fcntl.h>
#include <malloc.h>
#include <dirent.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <wtf/MonotonicTime.h>
#include <wtf/Threading.h>
#include <wtf/threads/BinarySemaphore.h>
#include <wtf/thylacine/HyphaCalls.h>

extern std::atomic<int> g_claimsToRefuse, g_offersToRefuse, g_pairsToRefuse, g_readsToRefuse, g_readsBeforeRefusal, g_emptyReadsToRefuse, g_refusedClaimError, g_refusedOfferError;
extern std::atomic<size_t> g_mostClaimedFiles, g_mostClaimedBytes;
size_t waitingFiles(); // Offered, and claimed by nobody yet.
namespace IPC {
extern std::atomic<size_t> g_unsentLimitOfAll;
}

namespace TestWebKitAPI {

static constexpr Seconds waitTime = 20_s;
static constexpr Seconds longestWait = 2_s; // The tool writes this and the limit of all unreceived into the connection.
static constexpr size_t unreceivedLimitOfAll = 128 * MB;
static constexpr size_t unreceivedLimit = 16 * MB;
static constexpr size_t unsentLimit = 16 * MB;
static constexpr size_t unsentLimitOfIdle = 64 * MB;
static constexpr size_t unsentLimitOfAll = 128 * MB;
static constexpr size_t bytesOfFile = 256 * KB;
static constexpr size_t bytesOfMessage = 1 * KB;
static constexpr int always = std::numeric_limits<int>::max();

struct HyphaTestMessage {
    static constexpr bool isSync = false;
    static constexpr bool isStreamEncodable = false;
    static constexpr bool isStreamBatched = false;
    static constexpr bool canDispatchOutOfOrder = false;
    static constexpr bool replyCanDispatchOutOfOrder = false;
    static constexpr IPC::MessageName name() { return IPC::MessageName::IPCTester_EmptyMessage; }
    Function<void(IPC::Encoder&)> fill;
    void encode(IPC::Encoder& encoder) { fill(encoder); }
};

// One that may go beside a stream.
struct StreamTestMessage : HyphaTestMessage {
    static constexpr IPC::MessageName name() { return IPC::MessageName::IPCStreamTester_EmptyMessage; }
};

class HyphaConnectionTest : public testing::Test, protected ConnectionTestBase {
public:
    using ConnectionTestBase::ensureConnectionWorkQueueEmpty;
    void SetUp() override
    {
        refuseNothing();
        setupBase();
    }
    void TearDown() override { teardownBase(); }

    // A test that failed halfway may have left some of these.
    static void refuseNothing()
    {
        g_claimsToRefuse = g_offersToRefuse = g_pairsToRefuse = g_readsToRefuse = g_readsBeforeRefusal = g_emptyReadsToRefuse = 0;
        g_mostClaimedFiles = g_mostClaimedBytes = SIZE_MAX;
        g_refusedClaimError = EMFILE;
        g_refusedOfferError = ENOMEM;
        IPC::g_unsentLimitOfAll = unsentLimitOfAll;
    }
    void send(uint64_t destination, Function<void(IPC::Encoder&)>&& fill)
    {
        EXPECT_EQ(a()->send(HyphaTestMessage { WTF::move(fill) }, destination), IPC::Error::NoError);
    }
    void sendBytes(uint64_t destination, size_t size, uint8_t value)
    {
        send(destination, [=](auto& encoder) {
            Vector<uint8_t> bytes(FillWith { }, size, value);
            encoder << static_cast<uint64_t>(size);
            encoder.encodeSpan(bytes.span());
        });
    }
    static bool runUntil(NOESCAPE const Function<bool()>& done, Seconds limit = waitTime)
    {
        auto end = MonotonicTime::now() + limit;
        while (!done()) {
            if (MonotonicTime::now() > end)
                return false;
            RunLoop::cycle();
            WTF::sleep(100_us);
        }
        return true;
    }
    // The same without running the loop, so that this thread receives nothing meanwhile.
    static bool sleepUntil(NOESCAPE const Function<bool()>& done, Seconds limit = waitTime)
    {
        auto end = MonotonicTime::now() + limit;
        while (!done()) {
            if (MonotonicTime::now() > end)
                return false;
            WTF::sleep(1_ms);
        }
        return true;
    }
    static bool waitForPending(IPC::Connection& connection, size_t count)
    {
        return sleepUntil([&] { return connection.pendingMessageCountForTesting() == count; });
    }
    // Every file that these tests send says in its first byte for whom it is.
    static bool hasItsFile(IPC::Decoder& decoder)
    {
        auto file = decoder.takeLastAttachment();
        uint8_t value;
        return file && *file && pread(file->value(), &value, 1, 0) == 1 && value == static_cast<uint8_t>(decoder.destinationID());
    }
    // Keeps the queue's thread of a connection until go() is called.
    struct HeldQueue {
        explicit HeldQueue(IPC::Connection& connection)
        {
            BinarySemaphore isHeld;
            connection.dispatchOnReceiveQueueForTesting([this, &isHeld] {
                isHeld.signal();
                m_go.wait();
                m_isDone.signal();
            });
            isHeld.wait();
        }
        void go() { m_go.signal(); m_isDone.wait(); }
        BinarySemaphore m_go, m_isDone;
    };
    static bool trySendFile(IPC::Connection& connection, uint64_t destination, size_t size = 64)
    {
        return connection.send(HyphaTestMessage { [&](auto& encoder) {
            auto memory = WebCore::SharedMemory::allocate(size);
            memory->mutableSpan()[0] = destination;
            encoder << *memory->createHandle(WebCore::SharedMemory::Protection::ReadOnly);
            Vector<uint8_t> bytes(FillWith { }, 700, 1);
            encoder.encodeSpan(bytes.span());
        } }, destination) == IPC::Error::NoError;
    }
    static void sendFile(IPC::Connection& connection, uint64_t destination)
    {
        EXPECT_TRUE(trySendFile(connection, destination));
    }
    static bool sendLarge(IPC::Connection& connection, size_t size)
    {
        return connection.send(HyphaTestMessage { [&](auto& encoder) {
            encoder.encodeSpan(Vector<uint8_t>(FillWith { }, size, 1).span());
        } }, 1) == IPC::Error::NoError;
    }
    void takeFiles(uint64_t& got, bool& good)
    {
        bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
            ++got;
            auto handle = decoder.decode<WebCore::SharedMemory::Handle>();
            auto memory = handle ? WebCore::SharedMemory::map(WTF::move(*handle), WebCore::SharedMemory::Protection::ReadOnly) : nullptr;
            good &= memory && memory->span()[0] == static_cast<uint8_t>(got) && decoder.destinationID() == got;
            return true;
        });
    }
    static size_t openDescriptors()
    {
        size_t count = 0;
        struct stat status;
        for (int fd = 0; fd < 4096; ++fd)
            count += !fstat(fd, &status) && !S_ISFIFO(status.st_mode); // a run loop keeps its wake pipe
        return count;
    }
};

TEST_F(HyphaConnectionTest, BodiesOfEverySize)
{
    ASSERT_TRUE(openBoth());
    Vector<size_t> sizes;
    for (size_t s = 0; s < 40; ++s)
        sizes.append(s);
    for (size_t s = 3900; s < 4200; ++s)
        sizes.append(s);
    for (size_t s = 32500; s < 32900; s += 7)
        sizes.append(s);
    sizes.append(1 << 20);
    size_t got = 0;
    bool good = true;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        auto size = decoder.decode<uint64_t>();
        good &= size && *size == sizes[got] && decoder.destinationID() == got + 1;
        auto bytes = decoder.decodeSpan<uint8_t>(*size);
        good &= bytes.size() == *size && std::ranges::all_of(bytes, [&](uint8_t b) { return b == static_cast<uint8_t>(got); });
        ++got;
        return true;
    });
    for (size_t i = 0; i < sizes.size(); ++i)
        sendBytes(i + 1, sizes[i], i);
    EXPECT_TRUE(runUntil([&] { return got == sizes.size(); }));
    EXPECT_TRUE(good);
    a()->invalidate();
    EXPECT_TRUE(bClient().waitForDidClose(waitTime));
    b()->invalidate();
}

// The sender gets far ahead: its queue fills while the other side is not open yet, and again while it
// reads slowly. Nothing is lost and nothing overtakes.
TEST_F(HyphaConnectionTest, OrderBehindAFullQueue)
{
    ASSERT_TRUE(openA());
    constexpr uint64_t count = 4000;
    for (uint64_t i = 1; i <= count; ++i)
        sendBytes(i, i % 900, i);
    WTF::sleep(50_ms);
    uint64_t got = 0;
    bool good = true;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        good &= decoder.destinationID() == ++got;
        if (!(got % 500))
            WTF::sleep(5_ms);
        return true;
    });
    ASSERT_TRUE(openB());
    EXPECT_TRUE(runUntil([&] { return got == count; }));
    EXPECT_TRUE(good);
    a()->invalidate();
    b()->invalidate();
}

// The same with files, which wait in offers.
TEST_F(HyphaConnectionTest, FilesBehindAFullQueue)
{
    size_t before = openDescriptors();
    ASSERT_TRUE(openA());
    constexpr uint64_t count = 140;
    for (uint64_t i = 1; i <= count; ++i) {
        send(i, [&](auto& encoder) {
            auto memory = WebCore::SharedMemory::allocate(64);
            memory->mutableSpan()[0] = i;
            encoder << *memory->createHandle(WebCore::SharedMemory::Protection::ReadOnly);
            Vector<uint8_t> bytes(FillWith { }, 700, 1);
            encoder.encodeSpan(bytes.span());
        });
    }
    uint64_t got = 0;
    bool good = true;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        ++got;
        auto handle = decoder.decode<WebCore::SharedMemory::Handle>();
        good &= !!handle;
        if (handle) {
            auto memory = WebCore::SharedMemory::map(WTF::move(*handle), WebCore::SharedMemory::Protection::ReadOnly);
            good &= memory && memory->span()[0] == static_cast<uint8_t>(got);
        }
        return true;
    });
    // Long enough for many attempts. None of them may offer the files again.
    WTF::sleep(400_ms);
    ASSERT_TRUE(openB());
    EXPECT_TRUE(runUntil([&] { return got == count; }));
    EXPECT_TRUE(good);
    EXPECT_LE(openDescriptors(), before + 8);
    a()->invalidate();
    b()->invalidate();
}

TEST_F(HyphaConnectionTest, ReadOnlyMemoryStaysReadOnly)
{
    ASSERT_TRUE(openBoth());
    auto memory = WebCore::SharedMemory::allocate(8192);
    ASSERT_TRUE(memory);
    memory->mutableSpan()[5] = 55;
    send(1, [&](auto& encoder) {
        encoder << *memory->createHandle(WebCore::SharedMemory::Protection::ReadOnly);
        encoder << *memory->createHandle(WebCore::SharedMemory::Protection::ReadWrite);
    });
    bool done = false;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        auto readOnly = decoder.decode<WebCore::SharedMemory::Handle>();
        auto readWrite = decoder.decode<WebCore::SharedMemory::Handle>();
        EXPECT_TRUE(readOnly && readWrite);
        int fd = readOnly->releaseHandle().release();
        EXPECT_EQ(mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), MAP_FAILED);
        EXPECT_EQ(write(fd, "x", 1), -1);
        auto view = WebCore::SharedMemory::map({ UnixFileDescriptor { fd, UnixFileDescriptor::Adopt }, 8192 }, WebCore::SharedMemory::Protection::ReadOnly);
        EXPECT_TRUE(view);
        EXPECT_EQ(view->span()[5], 55);
        auto writable = WebCore::SharedMemory::map(WTF::move(*readWrite), WebCore::SharedMemory::Protection::ReadWrite);
        EXPECT_TRUE(writable);
        writable->mutableSpan()[6] = 66;
        EXPECT_EQ(view->span()[6], 66);
        done = true;
        return true;
    });
    EXPECT_TRUE(runUntil([&] { return done; }));
    EXPECT_EQ(memory->span()[6], 66);
    a()->invalidate();
    b()->invalidate();
}

// Attachments keep their order and their gaps, whatever the size of the body.
TEST_F(HyphaConnectionTest, AttachmentsInOrder)
{
    ASSERT_TRUE(openBoth());
    for (bool isLarge : { false, true }) {
        send(1, [&](auto& encoder) {
            for (int i = 0; i < 20; ++i) {
                if (i % 3 == 1) {
                    encoder.addAttachment(UnixFileDescriptor { });
                    continue;
                }
                auto memory = WebCore::SharedMemory::allocate(64);
                memory->mutableSpan()[0] = i;
                encoder.addAttachment(memory->createHandle(WebCore::SharedMemory::Protection::ReadOnly)->releaseHandle());
            }
            Vector<uint8_t> bytes(FillWith { }, isLarge ? 100000 : 100, 7);
            encoder << static_cast<uint64_t>(bytes.size());
            encoder.encodeSpan(bytes.span());
        });
        bool done = false;
        bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
            for (int i = 0; i < 20; ++i) {
                auto fd = decoder.takeLastAttachment();
                EXPECT_TRUE(fd);
                EXPECT_EQ(!!*fd, i % 3 != 1) << i;
                if (*fd) {
                    auto memory = WebCore::SharedMemory::map({ WTF::move(*fd), 64 }, WebCore::SharedMemory::Protection::ReadOnly);
                    EXPECT_EQ(memory->span()[0], i);
                }
            }
            done = true;
            return true;
        });
        EXPECT_TRUE(runUntil([&] { return done; }));
    }
    a()->invalidate();
    b()->invalidate();
}

// What was sent before the sender closed still arrives, in order, and then the end.
TEST_F(HyphaConnectionTest, LastMessagesArriveBeforeTheEnd)
{
    ASSERT_TRUE(openA());
    for (uint64_t i = 1; i <= 100; ++i)
        sendBytes(i, 10, i);
    a()->invalidate();
    ensureConnectionWorkQueueEmpty(*a());
    // Writing back to a sender who is gone does not cut the reading short.
    ASSERT_TRUE(openB());
    b()->send(MockTestMessage1 { }, 5);
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    auto messages = bClient().takeMessages();
    ASSERT_EQ(messages.size(), 100u);
    for (uint64_t i = 0; i < 100; ++i)
        EXPECT_EQ(messages[i].destinationID, i + 1);
    b()->invalidate();
}

// The same with files, whose offers would end with the sender's end. The other side opens late here.
TEST_F(HyphaConnectionTest, LastFilesArriveBeforeTheEnd)
{
    size_t before = openDescriptors();
    ASSERT_TRUE(openA());
    for (uint64_t i = 1; i <= 20; ++i)
        sendFile(*a(), i);
    EXPECT_EQ(a()->flushSentMessages(waitTime), IPC::Error::NoError);
    a()->invalidate();
    deleteA();
    WTF::sleep(20_ms);
    uint64_t got = 0;
    bool good = true;
    takeFiles(got, good);
    ASSERT_TRUE(openB());
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_EQ(got, 20u);
    EXPECT_TRUE(good);
    EXPECT_TRUE(runUntil([&] { return openDescriptors() <= before - 2; }, 5_s));
    b()->invalidate();
}

TEST_F(HyphaConnectionTest, LastFilesArriveFromBehindAFullQueue)
{
    size_t before = openDescriptors();
    ASSERT_TRUE(openA());
    constexpr uint64_t count = 140;
    for (uint64_t i = 1; i <= count; ++i)
        sendFile(*a(), i);
    uint64_t got = 0;
    bool good = true;
    takeFiles(got, good);
    ASSERT_TRUE(openB());
    EXPECT_EQ(a()->flushSentMessages(waitTime), IPC::Error::NoError);
    a()->invalidate();
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_EQ(got, count);
    EXPECT_TRUE(good);
    EXPECT_TRUE(runUntil([&] { return openDescriptors() <= before - 2; }, 5_s));
    b()->invalidate();
}

// A message that cannot be sent is the end: all before it arrives, nothing after it, and both sides know.
TEST_F(HyphaConnectionTest, MessageThatCannotBeSent)
{
    size_t before = openDescriptors();
    ASSERT_TRUE(openA());
    int pipeEnds[2];
    ASSERT_EQ(pipe(pipeEnds), 0);
    {
        HeldQueue queue { *a() };
        for (uint64_t i = 1; i <= 5; ++i)
            sendFile(*a(), i);
        send(6, [&](auto& encoder) { encoder.addAttachment(UnixFileDescriptor { pipeEnds[0], UnixFileDescriptor::Adopt }); });
        for (uint64_t i = 7; i <= 9; ++i)
            EXPECT_EQ(a()->send(MockTestMessage1 { }, i), IPC::Error::NoError);
        queue.go();
    }
    EXPECT_NE(a()->flushSentMessages(waitTime), IPC::Error::NoError);
    EXPECT_TRUE(runUntil([&] { return aClient().gotDidClose(); }));
    uint64_t got = 0;
    bool good = true;
    takeFiles(got, good);
    ASSERT_TRUE(openB());
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_EQ(got, 5u);
    EXPECT_TRUE(good);
    EXPECT_TRUE(runUntil([&] { return openDescriptors() <= before - 2; }, 5_s));
    close(pipeEnds[1]);
    a()->invalidate();
    b()->invalidate();
}

// The same before the connection has read anything. It still learns when the other side is gone.
TEST_F(HyphaConnectionTest, EndsBeforeItsFirstRead)
{
    size_t before = openDescriptors();
    int pipeEnds[2];
    ASSERT_EQ(pipe(pipeEnds), 0);
    {
        HeldQueue queue { *a() };
        sendFile(*a(), 1);
        send(2, [&](auto& encoder) { encoder.addAttachment(UnixFileDescriptor { pipeEnds[0], UnixFileDescriptor::Adopt }); });
        ASSERT_TRUE(openA());
        queue.go();
    }
    EXPECT_TRUE(runUntil([&] { return aClient().gotDidClose(); }));
    b()->invalidate();
    deleteB();
    EXPECT_TRUE(runUntil([&] { return openDescriptors() <= before - 2; }, longestWait / 2));
    close(pipeEnds[1]);
}

// The other side is the one that made the connection. It is trusted, and its files are taken at once.
TEST_F(HyphaConnectionTest, TakesEverythingOfTheMaker)
{
    ASSERT_TRUE(openBoth());
    for (uint64_t i = 1; i <= 80; ++i)
        sendFile(*a(), i);
    for (uint64_t i = 81; i <= 120; ++i)
        sendBytes(i, 1 << 20, 1);
    EXPECT_TRUE(waitForPending(*b(), 120));
    EXPECT_EQ(waitingFiles(), 0u);
    uint64_t got = 0;
    bool good = true;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        good &= decoder.destinationID() == ++got && (got > 80 || hasItsFile(decoder));
        return true;
    });
    EXPECT_TRUE(runUntil([&] { return got == 120; }));
    EXPECT_TRUE(good);
}

// What it holds and has not received yet leaves no room for more. Its own thread gives that back, and
// may be busy for longer than anything else is waited for.
TEST_F(HyphaConnectionTest, WaitsForRoomThatItsOwnMessagesTake)
{
    ASSERT_TRUE(openBoth());
    g_mostClaimedFiles = 10;
    for (uint64_t i = 1; i <= 30; ++i)
        sendFile(*a(), i);
    EXPECT_TRUE(waitForPending(*b(), 30));
    WTF::sleep(longestWait * 1.3);
    uint64_t got = 0;
    bool good = true;
    takeFiles(got, good);
    EXPECT_TRUE(runUntil([&] { return got == 30; }));
    EXPECT_TRUE(good);
}

TEST_F(HyphaConnectionTest, ClaimThatNeverFindsRoom)
{
    ASSERT_TRUE(openBoth());
    g_claimsToRefuse = always;
    auto start = MonotonicTime::now();
    a()->send(MockTestMessage1 { }, 1);
    sendFile(*a(), 2);
    a()->send(MockTestMessage1 { }, 3);
    EXPECT_TRUE(runUntil([&] { return aClient().gotDidClose() && bClient().gotDidClose(); }));
    EXPECT_GT(MonotonicTime::now() - start, longestWait * 0.9);
    EXPECT_EQ(bClient().takeMessages().size(), 1u);
    EXPECT_GT(g_claimsToRefuse, always - 700);
}


// Receives on a queue of its own, which a test can hold.
class QueueReceiver final : public IPC::WorkQueueMessageReceiver<WTF::DestructionThread::Any> {
public:
    enum class Files : bool { No, Yes };
    static Ref<QueueReceiver> create(IPC::Connection& connection, Files files = Files::Yes)
    {
        Ref receiver = adoptRef(*new QueueReceiver(files));
        connection.addWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester, receiver->queue, receiver);
        return receiver;
    }
    void didReceiveMessage(IPC::Connection& connection, IPC::Decoder& decoder) final
    {
        isGood = isGood && decoder.destinationID() == ++got && (m_files == Files::No || HyphaConnectionTest::hasItsFile(decoder));
        if (whileHandling)
            whileHandling(connection);
    }
    void hold()
    {
        queue->dispatch([protectedThis = Ref { *this }] { protectedThis->m_go.wait(); });
    }
    void go() { m_go.signal(); }
    void finish()
    {
        BinarySemaphore isDone;
        queue->dispatch([&] { isDone.signal(); });
        isDone.wait();
    }
    const Ref<WorkQueue> queue { WorkQueue::create("QueueReceiver"_s) };
    std::atomic<uint64_t> got { 0 };
    std::atomic<bool> isGood { true };
    Function<void(IPC::Connection&)> whileHandling; // Set before anything comes.
private:
    explicit QueueReceiver(Files files)
        : m_files(files)
    {
    }
    const Files m_files;
    BinarySemaphore m_go;
};

// The side that made the connection may be busy when the other one closes. It still receives all that
// was sent.
TEST_F(HyphaConnectionTest, LastFilesOfTheOtherSide)
{
    size_t before = openDescriptors();
    ASSERT_TRUE(openBoth());
    for (uint64_t i = 1; i <= 20; ++i)
        sendFile(*b(), i);
    b()->invalidate();
    WTF::sleep(longestWait / 4);
    uint64_t got = 0;
    bool good = true;
    aClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        good &= decoder.destinationID() == ++got && hasItsFile(decoder);
        return true;
    });
    EXPECT_TRUE(runUntil([&] { return aClient().gotDidClose(); }));
    EXPECT_EQ(got, 20u);
    EXPECT_TRUE(good);
    EXPECT_TRUE(runUntil([&] { return openDescriptors() <= before - 2; }, longestWait / 4));
}

// The same when they are for another thread, which has them long after the connection is through.
TEST_F(HyphaConnectionTest, LastFilesForAnotherThread)
{
    size_t before = openDescriptors();
    ASSERT_TRUE(openBoth());
    Ref receiver = QueueReceiver::create(*a());
    receiver->hold();
    for (uint64_t i = 1; i <= 20; ++i)
        sendFile(*b(), i);
    b()->invalidate();
    EXPECT_TRUE(runUntil([&] { return aClient().gotDidClose(); }));
    WTF::sleep(longestWait / 4);
    EXPECT_EQ(receiver->got, 0u);
    receiver->go();
    receiver->finish();
    EXPECT_EQ(receiver->got, 20u);
    EXPECT_TRUE(receiver->isGood);
    EXPECT_TRUE(runUntil([&] { return openDescriptors() <= before - 2; }, longestWait / 4));
    a()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

TEST_F(HyphaConnectionTest, NoRoomForAConnection)
{
    g_pairsToRefuse = 1;
    EXPECT_FALSE(IPC::Connection::createConnectionIdentifierPair());
    EXPECT_TRUE(IPC::Connection::createConnectionIdentifierPair());
}

// A large message and what was sent after it, all behind a queue that is long full.
TEST_F(HyphaConnectionTest, EverythingSentArrivesBeforeTheEnd)
{
    ASSERT_TRUE(openA());
    sendBytes(1, 1 << 20, 1);
    sendBytes(2, 10, 2);
    sendBytes(3, 1 << 20, 3);
    a()->invalidate();
    deleteA();
    ASSERT_TRUE(openB());
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    auto messages = bClient().takeMessages();
    ASSERT_EQ(messages.size(), 3u);
    for (uint64_t i = 0; i < 3; ++i)
        EXPECT_EQ(messages[i].destinationID, i + 1);
    b()->invalidate();
}

// The side that made the connection reads so far ahead of its receivers, and on when they are done.
TEST_F(HyphaConnectionTest, ReadsSoManyBodiesAhead)
{
    ASSERT_TRUE(openBoth());
    size_t got = 0;
    aClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder&) { return !!++got; });
    for (uint64_t i = 1; i <= 40; ++i) {
        EXPECT_EQ(b()->send(HyphaTestMessage { [](auto& encoder) {
            Vector<uint8_t> bytes(FillWith { }, 1 << 20, 1);
            encoder.encodeSpan(bytes.span());
        } }, i), IPC::Error::NoError);
    }
    EXPECT_TRUE(waitForPending(*a(), unreceivedLimit / MB));
    WTF::sleep(200_ms);
    EXPECT_EQ(a()->pendingMessageCountForTesting(), unreceivedLimit / MB);
    EXPECT_TRUE(runUntil([&] { return got == 40; }));
}

// A body of any size needs no file, so no peer can use up what others need for theirs.
TEST_F(HyphaConnectionTest, BodyNeedsNoFile)
{
    g_offersToRefuse = always;
    ASSERT_TRUE(openBoth());
    sendBytes(1, 3 << 20, 1);
    EXPECT_TRUE(runUntil([&] { return bClient().takeMessages().size() == 1; }));
    EXPECT_EQ(g_offersToRefuse, always);
    g_offersToRefuse = 0;
}

// Sent is what the other side can read.
TEST_F(HyphaConnectionTest, FlushWaitsForTheWholeMessage)
{
    ASSERT_TRUE(openA());
    sendBytes(1, 3 << 20, 1);
    ensureConnectionWorkQueueEmpty(*a()); // It is being sent now, and no other waits.
    EXPECT_EQ(a()->flushSentMessages(100_ms), IPC::Error::Timeout);
    ASSERT_TRUE(openB());
    EXPECT_EQ(a()->flushSentMessages(waitTime), IPC::Error::NoError);
    EXPECT_TRUE(runUntil([&] { return bClient().takeMessages().size() == 1; }));
}

// An offer that finds no memory, or an end where too many wait, is made again, and nothing overtakes it.
TEST_F(HyphaConnectionTest, OfferWaits)
{
    ASSERT_TRUE(openBoth());
    uint64_t got = 0;
    bool good = true;
    takeFiles(got, good);
    for (int error : { ENOMEM, EAGAIN }) {
        g_refusedOfferError = error;
        g_offersToRefuse = 7;
        uint64_t before = got;
        for (uint64_t i = 1; i <= 3; ++i)
            sendFile(*a(), before + i);
        EXPECT_TRUE(runUntil([&] { return got == before + 3; }));
        EXPECT_EQ(g_offersToRefuse, 0);
    }
    EXPECT_TRUE(good);
}

TEST_F(HyphaConnectionTest, OfferThatNeverFindsMemory)
{
    ASSERT_TRUE(openBoth());
    g_refusedOfferError = ENOMEM;
    g_offersToRefuse = always;
    auto start = MonotonicTime::now();
    a()->send(MockTestMessage1 { }, 1);
    sendFile(*a(), 2);
    a()->send(MockTestMessage1 { }, 3);
    EXPECT_TRUE(runUntil([&] { return aClient().gotDidClose() && bClient().gotDidClose(); }));
    EXPECT_GT(MonotonicTime::now() - start, longestWait * 0.9);
    EXPECT_EQ(bClient().takeMessages().size(), 1u);
    EXPECT_GT(g_offersToRefuse, always - 2000);
    g_offersToRefuse = 0;
}

// The other side takes its files as late as it likes.
TEST_F(HyphaConnectionTest, OfferWaitsForTheOtherSide)
{
    ASSERT_TRUE(openBoth());
    uint64_t got = 0;
    bool good = true;
    takeFiles(got, good);
    g_refusedOfferError = EAGAIN;
    g_offersToRefuse = always;
    sendFile(*a(), 1);
    EXPECT_FALSE(runUntil([&] { return aClient().gotDidClose() || got; }, longestWait * 1.5));
    g_offersToRefuse = 0;
    EXPECT_TRUE(runUntil([&] { return got == 1; }));
    EXPECT_TRUE(good);
}

// The caller is told, and the connection goes on.
TEST_F(HyphaConnectionTest, MessageThatIsTooLarge)
{
    ASSERT_TRUE(openBoth());
    auto fill = [](size_t count, size_t size) {
        return HyphaTestMessage { [=](auto& encoder) {
            for (size_t i = 0; i < count; ++i)
                encoder.addAttachment({ });
            Vector<uint8_t> bytes(FillWith { }, size, 1);
            encoder.encodeSpan(bytes.span());
        } };
    };
    EXPECT_EQ(a()->send(fill(254, 0), 1), IPC::Error::NoError);
    EXPECT_EQ(a()->send(fill(255, 0), 2), IPC::Error::FailedToEncodeMessageArguments);
    EXPECT_EQ(a()->send(fill(0, 128 << 20), 3), IPC::Error::FailedToEncodeMessageArguments);
    EXPECT_EQ(a()->send(fill(0, 10), 4), IPC::Error::NoError);
    size_t got = 0;
    EXPECT_TRUE(runUntil([&] { return (got += bClient().takeMessages().size()) == 2; }));
    EXPECT_FALSE(aClient().gotDidClose());
}

// Whoever waits for a reply has to learn that there is none.
class HyphaReplyTest : public HyphaConnectionTest, public testing::WithParamInterface<IPC::MessageName> { };
TEST_P(HyphaReplyTest, TooLarge)
{
    ASSERT_TRUE(openBoth());
    auto reply = makeUniqueRef<IPC::Encoder>(GetParam(), 1);
    for (size_t i = 0; i < 255; ++i)
        reply->addAttachment({ });
    EXPECT_EQ(a()->sendSyncReply(WTF::move(reply)), IPC::Error::NoError);
    EXPECT_TRUE(runUntil([&] { return aClient().gotDidClose() && bClient().gotDidClose(); }));
}
INSTANTIATE_TEST_SUITE_P(Replies, HyphaReplyTest, testing::Values(IPC::MessageName::SyncMessageReply, IPC::MessageName::IPCTester_EmptyMessageWithReplyReply));

// Neither side takes the other's files any more, and neither waits for the other.
TEST_F(HyphaConnectionTest, BothCloseWithFilesOffered)
{
    size_t before = openDescriptors();
    ASSERT_TRUE(openBoth());
    for (uint64_t i = 1; i <= 100; ++i) {
        sendFile(*a(), i);
        sendFile(*b(), i);
    }
    a()->invalidate();
    b()->invalidate();
    EXPECT_TRUE(runUntil([&] { return openDescriptors() <= before - 2; }, 5_s));
    aClient().takeMessages();
    bClient().takeMessages();
}

// The other side never reads. Invalidating is as quick as ever, and so is the end of the queue.
TEST_F(HyphaConnectionTest, InvalidateBehindAFullQueue)
{
    ASSERT_TRUE(openA());
    for (uint64_t i = 1; i <= 2000; ++i)
        sendBytes(i, 1000, i);
    WTF::sleep(50_ms);
    auto start = MonotonicTime::now();
    a()->invalidate();
    ensureConnectionWorkQueueEmpty(*a());
    EXPECT_LT(MonotonicTime::now() - start, 1_s);
}

struct SyncTestMessage {
    static constexpr bool isSync = true;
    static constexpr bool canDispatchOutOfOrder = true;
    static constexpr bool replyCanDispatchOutOfOrder = false;
    static constexpr IPC::MessageName name() { return IPC::MessageName::IPCTester_SyncPing; }
    using ReplyArguments = std::tuple<>;
    void encode(IPC::Encoder&) { }
};

using MaybeFile = std::optional<WebCore::SharedMemory::Handle>;

struct SyncTestMessageForAFile : SyncTestMessage {
    using ReplyArguments = std::tuple<MaybeFile>;
};

struct AsyncTestMessage {
    static constexpr bool isSync = false;
    static constexpr bool replyCanDispatchOutOfOrder = true;
    static constexpr IPC::MessageName name() { return IPC::MessageName::IPCTester_EmptyMessageWithReply; }
    static constexpr IPC::MessageName asyncMessageReplyName() { return IPC::MessageName::IPCTester_EmptyMessageWithReplyReply; }
    using ReplyArguments = std::tuple<uint64_t>;
    using Promise = WTF::NativePromise<uint64_t, IPC::Error>;
    void encode(IPC::Encoder&) { }
};

struct AsyncTestMessageForAFile : AsyncTestMessage {
    using ReplyArguments = std::tuple<MaybeFile>;
    using Promise = WTF::NativePromise<MaybeFile, IPC::Error>;
};

// A program that must not end for a message that it cannot send says so here.
TEST_F(HyphaConnectionTest, SyncMessageThatIsTooLarge)
{
    struct Message : SyncTestMessage {
        void encode(IPC::Encoder& encoder)
        {
            for (size_t i = 0; i < 255; ++i)
                encoder.addAttachment({ });
        }
    };
    a()->setShouldExitOnSyncMessageSendFailure(true);
    ASSERT_TRUE(openBoth());
    EXPECT_EQ(a()->sendSync(Message { }, 1, waitTime).error(), IPC::Error::FailedToEncodeMessageArguments);
    a()->send(MockTestMessage1 { }, 2);
    EXPECT_TRUE(runUntil([&] { return bClient().takeMessages().size() == 1; }));
}

// A sender that is not this code, at its end of a connection that this process has made.
struct RawEnd {
    enum Part : uint32_t { First = 1, Further, Closing };
    struct Header {
        uint32_t part;
        uint32_t attachmentCount;
        int64_t offerNumber;
        uint64_t bodySize;
    };
    static Vector<uint8_t> goodBody(uint64_t destination, IPC::MessageName name = IPC::MessageName::IPCTester_EmptyMessage)
    {
        IPC::Encoder encoder(name, destination);
        return Vector<uint8_t>(encoder.span());
    }
    void put(Header header, std::span<const uint8_t> rights = { }, std::span<const uint8_t> body = { }, size_t cut = 0)
    {
        Vector<uint8_t> bytes;
        bytes.append(asByteSpan(header));
        bytes.append(rights);
        bytes.append(body);
        bytes.shrink(bytes.size() - cut);
        ASSERT_EQ(write(raw.value(), bytes.span().data(), bytes.size()), static_cast<ssize_t>(bytes.size()));
    }
    enum class Offer : bool { Stays, IsGone };
    void putFile(uint64_t destination, IPC::MessageName name = IPC::MessageName::IPCTester_EmptyMessage, size_t count = 1, Offer offer = Offer::Stays, size_t size = 64)
    {
        auto memory = WebCore::SharedMemory::allocate(size);
        memory->mutableSpan()[0] = destination;
        auto file = memory->createHandle(WebCore::SharedMemory::Protection::ReadOnly)->releaseHandle();
        Vector<Hypha::OfferedFile> offered(FillWith { }, count, Hypha::OfferedFile { static_cast<uint32_t>(file.value()), 9 });
        int64_t number;
        // There may be too many that wait, but not for long.
        for (auto end = MonotonicTime::now() + 5_s; (number = Hypha::offer(raw.value(), offered.span().data(), count)) == -EAGAIN && MonotonicTime::now() < end; )
            WTF::sleep(1_ms);
        ASSERT_GT(number, 0);
        lastOffer = number;
        Vector<uint8_t> rights(FillWith { }, count, 9);
        if (offer == Offer::IsGone)
            EXPECT_EQ(Hypha::dropOffer(raw.value(), number), 0);
        IPC::Encoder encoder(name, destination);
        if (name == IPC::MessageName::IPCTester_SyncPing) {
            encoder.setShouldDispatchMessageWhenWaitingForSyncReply(IPC::ShouldDispatchWhenWaitingForSyncReply::Yes);
            encoder << IPC::Connection::SyncRequestID::generate();
        }
        put({ First, static_cast<uint32_t>(count), number, encoder.span().size() }, rights.span(), encoder.span());
    }
    // The end of a message is what is left out. False when the other side is gone.
    bool putLarge(uint64_t destination, size_t size, size_t leftOut = 0, IPC::MessageName name = IPC::MessageName::IPCTester_EmptyMessage)
    {
        std::array<uint8_t, 4096> message;
        if (!body.size()) {
            IPC::Encoder encoder(name, destination);
            encoder.encodeSpan(Vector<uint8_t>(FillWith { }, message.size(), 1).span());
            body = Vector<uint8_t>(encoder.span());
            bodySize = body.size() - message.size() + size;
        }
        while (sent < bodySize - leftOut) {
            Header header { static_cast<uint32_t>(sent ? Further : First), 0, 0, bodySize };
            size_t part = std::min(bodySize - leftOut - sent, message.size() - sizeof(header));
            message.fill(1);
            memcpySpan(std::span<uint8_t> { message }, asByteSpan(header));
            if (sent < body.size()) {
                auto beginning = body.span().subspan(sent);
                memcpySpan(std::span<uint8_t> { message }.subspan(sizeof(header)), beginning.first(std::min(part, beginning.size())));
            }
            if (write(raw.value(), message.data(), sizeof(header) + part) < 0)
                return false;
            sent += part;
        }
        if (!leftOut) {
            body = { };
            sent = 0;
        }
        return true;
    }
    // One that a thread receives which waits for a reply.
    void putSync(uint64_t destination)
    {
        IPC::Encoder encoder(IPC::MessageName::IPCTester_SyncPing, destination);
        encoder.setShouldDispatchMessageWhenWaitingForSyncReply(IPC::ShouldDispatchWhenWaitingForSyncReply::Yes);
        encoder << IPC::Connection::SyncRequestID::generate();
        put({ First, 0, 0, encoder.span().size() }, { }, encoder.span());
    }
    // One that its receiver finds invalid.
    void putInvalid(uint64_t destination)
    {
        IPC::Encoder encoder(IPC::MessageName::WrappedAsyncMessageForTesting, destination);
        encoder.setShouldDispatchMessageWhenWaitingForSyncReply(IPC::ShouldDispatchWhenWaitingForSyncReply::Yes);
        encoder << static_cast<uint64_t>(5);
        put({ First, 0, 0, encoder.span().size() }, { }, encoder.span());
    }
    std::unique_ptr<IPC::Decoder> readMessage()
    {
        std::array<uint8_t, 4096> bytes;
        ssize_t size = read(raw.value(), bytes.data(), bytes.size());
        EXPECT_GT(size, static_cast<ssize_t>(sizeof(Header)));
        return IPC::Decoder::create(std::span<const uint8_t> { bytes }.first(size).subspan(sizeof(Header)), { });
    }
    // Until the other side has nothing more to send.
    void readAll(IPC::Connection& sender)
    {
        std::array<uint8_t, 4096> bytes;
        while (sender.unsentBytesForTesting()) {
            struct pollfd end { raw.value(), POLLIN, 0 };
            if (poll(&end, 1, 10) == 1 && read(raw.value(), bytes.data(), bytes.size()) <= 0)
                return;
        }
    }
    void readSome(size_t size)
    {
        std::array<uint8_t, 4096> bytes;
        ssize_t count;
        for (size_t got = 0; got < size && (count = read(raw.value(), bytes.data(), bytes.size())) > 0; got += count) { }
    }
    uint64_t readSyncRequest() { return readMessage()->syncRequestID().toUInt64(); }
    uint64_t readAsyncRequest() { return readMessage()->decode<IPC::AsyncReplyID>()->toUInt64(); }
    void readRequestAndReply(NOESCAPE const Function<void()>& beforeTheReply)
    {
        IPC::Encoder reply(IPC::MessageName::SyncMessageReply, readSyncRequest());
        beforeTheReply();
        put({ First, 0, 0, reply.span().size() }, { }, reply.span());
    }
    void putAsyncReply(uint64_t request, uint64_t value)
    {
        IPC::Encoder reply(AsyncTestMessage::asyncMessageReplyName(), request);
        reply << value;
        put({ First, 0, 0, reply.span().size() }, { }, reply.span());
    }
    void putReplyWithoutAValue(uint64_t request)
    {
        IPC::Encoder reply(AsyncTestMessage::asyncMessageReplyName(), request);
        put({ First, 0, 0, reply.span().size() }, { }, reply.span());
    }
    void putFileReply(uint64_t request, IPC::MessageName name, Offer offer = Offer::Stays)
    {
        auto memory = WebCore::SharedMemory::allocate(64);
        memory->mutableSpan()[0] = valueOfFile;
        IPC::Encoder reply(name, request);
        reply << MaybeFile { memory->createHandle(WebCore::SharedMemory::Protection::ReadOnly) };
        auto attachments = reply.releaseAttachments();
        ASSERT_EQ(attachments.size(), 1u);
        Hypha::OfferedFile offered { static_cast<uint32_t>(attachments[0].value()), 9 };
        int64_t number = Hypha::offer(raw.value(), &offered, 1);
        ASSERT_GT(number, 0);
        if (offer == Offer::IsGone)
            EXPECT_EQ(Hypha::dropOffer(raw.value(), number), 0);
        uint8_t rights[] = { 9 };
        put({ First, 1, number, reply.span().size() }, rights, reply.span());
    }
    static bool isFileOfAReply(MaybeFile&& handle)
    {
        auto memory = handle ? WebCore::SharedMemory::map(WTF::move(*handle), WebCore::SharedMemory::Protection::ReadOnly) : nullptr;
        return memory && memory->span()[0] == valueOfFile;
    }
    static constexpr uint8_t valueOfFile = 77;
    // Whether the other side closes its end in this time.
    bool isClosedWithin(Seconds limit)
    {
        struct pollfd end { raw.value(), 0, 0 };
        return poll(&end, 1, limit.milliseconds()) == 1;
    }
    void putGood(uint64_t destination, IPC::MessageName name = IPC::MessageName::IPCTester_EmptyMessage)
    {
        auto body = goodBody(destination, name);
        put({ First, 0, 0, body.size() }, { }, body.span());
    }
    static Vector<uint8_t> goodMessage(uint64_t destination)
    {
        auto body = goodBody(destination);
        Vector<uint8_t> message;
        message.append(asByteSpan(Header { First, 0, 0, body.size() }));
        message.append(body.span());
        return message;
    }
    UnixFileDescriptor raw;
    int64_t lastOffer { 0 };
    Vector<uint8_t> body; // Of a large message, whose other bytes are all 1.
    size_t bodySize { 0 };
    size_t sent { 0 };
};

// One connection more.
struct OtherConnection : RawEnd {
    OtherConnection()
    {
        auto pair = IPC::Connection::createConnectionIdentifierPair();
        raw = UnixFileDescriptor { pair->client.release(), UnixFileDescriptor::Adopt };
        connection = IPC::Connection::createServerConnection(WTF::move(pair->server));
        EXPECT_TRUE(connection->open(client));
    }
    ~OtherConnection()
    {
        connection->invalidate();
        client->takeMessages();
        client->takeInvalidMessages();
    }
    // It is there when this returns, all of it.
    void giveLarge(size_t size, uint64_t destination = 1, IPC::MessageName name = IPC::MessageName::IPCTester_EmptyMessage)
    {
        EXPECT_TRUE(putLarge(destination, size, 0, name));
        int unread = 0;
        EXPECT_TRUE(HyphaConnectionTest::sleepUntil([&] { return !ioctl(raw.value(), TIOCOUTQ, &unread) && !unread; }));
        HyphaConnectionTest::ensureConnectionWorkQueueEmpty(*connection);
        EXPECT_GT(connection->unreceivedBytesForTesting(), size);
    }
    RefPtr<IPC::Connection> connection;
    Ref<MockConnectionClient> client { MockConnectionClient::create() };
};

// One that the other side has made. This side trusts it, and claims some files early.
struct MadeElsewhere : RawEnd {
    MadeElsewhere()
    {
        auto pair = IPC::Connection::createConnectionIdentifierPair();
        raw = UnixFileDescriptor { pair->server.handle.release(), UnixFileDescriptor::Adopt };
        connection = IPC::Connection::createClientConnection(IPC::Connection::Identifier { UnixFileDescriptor { pair->client.release(), UnixFileDescriptor::Adopt } });
        client->setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
            good &= decoder.destinationID() == ++got && HyphaConnectionTest::hasItsFile(decoder);
            return true;
        });
        EXPECT_TRUE(connection->open(client));
    }
    ~MadeElsewhere() { connection->invalidate(); }
    RefPtr<IPC::Connection> connection;
    Ref<MockConnectionClient> client { MockConnectionClient::create() };
    uint64_t got { 0 };
    bool good { true };
};

class RawEndTest : public HyphaConnectionTest, public RawEnd {
public:
    void SetUp() override
    {
        refuseNothing();
        WTF::initializeMainThread();
        auto pair = IPC::Connection::createConnectionIdentifierPair();
        raw = UnixFileDescriptor { pair->client.release(), UnixFileDescriptor::Adopt };
        m_connections[1].connection = IPC::Connection::createServerConnection(WTF::move(pair->server));
        ASSERT_TRUE(openB());
    }
    void TearDown() override
    {
        refuseNothing();
        b()->invalidate();
        ensureConnectionWorkQueueEmpty(*b());
        m_connections[1].connection = nullptr;
        bClient().takeMessages();
    }
    void expectEnd()
    {
        EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
        EXPECT_EQ(bClient().takeMessages().size(), 1u);
        EXPECT_EQ(bClient().takeInvalidMessages().size(), 0u);
        EXPECT_TRUE(isClosedWithin(1_s));
    }
    void takeRawFiles(uint64_t& got, bool& good)
    {
        bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
            good &= decoder.destinationID() == ++got && hasItsFile(decoder);
            return true;
        });
    }
};

TEST_F(RawEndTest, NoHeader) { putGood(1); ASSERT_EQ(write(raw.value(), "abc", 3), 3); expectEnd(); }
TEST_F(RawEndTest, HeaderAlone) { putGood(1); put({ First, 0, 0, 0 }); expectEnd(); }
TEST_F(RawEndTest, HeaderWithoutABody) { putGood(1); put({ First, 0, 0, 40 }); expectEnd(); }
TEST_F(RawEndTest, AttachmentsWithoutABody) { putGood(1); uint8_t none[] = { 0 }; put({ First, 1, 0, 40 }, none); expectEnd(); }
TEST_F(RawEndTest, ClosingHeader) { putGood(1); put({ Closing, 0, 0, 0 }); expectEnd(); }
TEST_F(RawEndTest, MoreAttachmentsThanBytes) { putGood(1); uint8_t none[] = { 0 }; put({ First, 200, 0, 40 }, none); expectEnd(); }
TEST_F(RawEndTest, FarTooManyAttachments) { putGood(1); uint8_t none[] = { 0 }; put({ First, 0xffffffff, 1, 40 }, none); expectEnd(); }
TEST_F(RawEndTest, OneAttachmentTooMany) { putGood(1); Vector<uint8_t> none(FillWith { }, 255, 0); auto body = goodBody(2); put({ First, 255, 0, body.size() }, none.span(), body.span()); expectEnd(); }
TEST_F(RawEndTest, BodyLongerThanItSays) { putGood(1); auto body = goodBody(2); put({ First, 0, 0, body.size() - 8 }, { }, body.span()); expectEnd(); }
TEST_F(RawEndTest, HugeBody) { putGood(1); auto body = goodBody(2); put({ First, 0, 0, ~0ull }, { }, body.span()); expectEnd(); }
TEST_F(RawEndTest, BodyLargerThanAny) { putGood(1); auto body = goodBody(2); put({ First, 0, 0, (128ull << 20) + 1 }, { }, body.span()); expectEnd(); }
TEST_F(RawEndTest, MoreOfNothing) { putGood(1); auto body = goodBody(2); put({ Further, 0, 0, body.size() }, { }, body.span()); expectEnd(); }
TEST_F(RawEndTest, StartInsideAMessage) { putGood(1); auto body = goodBody(2); put({ First, 0, 0, body.size() * 2 }, { }, body.span()); put({ First, 0, 0, body.size() * 3 }, { }, body.span()); expectEnd(); }
TEST_F(RawEndTest, ClosingInsideAMessage) { putGood(1); auto body = goodBody(2); put({ First, 0, 0, body.size() * 2 }, { }, body.span()); put({ Closing, 0, 0, 0 }); expectEnd(); }
TEST_F(RawEndTest, MoreThanTheRest) { putGood(1); auto body = goodBody(2); put({ First, 0, 0, body.size() + 1 }, { }, body.span()); put({ Further, 0, 0, 0 }, { }, body.span()); expectEnd(); }
TEST_F(RawEndTest, NothingMore) { putGood(1); auto body = goodBody(2); put({ First, 0, 0, body.size() + 1 }, { }, body.span()); put({ Further, 0, 0, 0 }); expectEnd(); }
TEST_F(RawEndTest, EndInsideAMessage) { putGood(1); auto body = goodBody(2); put({ First, 0, 0, body.size() + 1 }, { }, body.span()); raw = { }; EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); })); EXPECT_EQ(bClient().takeMessages().size(), 1u); }

class RawEndPartTest : public RawEndTest, public testing::WithParamInterface<uint32_t> { };
TEST_P(RawEndPartTest, NoSuchPart)
{
    putGood(1);
    auto body = goodBody(2);
    put({ First, 0, 0, body.size() }, { }, body.span().first(8));
    put({ GetParam(), 0, 0, body.size() }, { }, body.span().subspan(8)); // it would complete the message
    expectEnd();
}
INSTANTIATE_TEST_SUITE_P(Parts, RawEndPartTest, testing::Values(0u, 4u, 0xffffffffu));

// Any number of parts of any size, and the files of a message whose last part comes much later.
TEST_F(RawEndTest, BodyInParts)
{
    auto memory = WebCore::SharedMemory::allocate(64);
    auto file = memory->createHandle(WebCore::SharedMemory::Protection::ReadOnly)->releaseHandle();
    Hypha::OfferedFile offered { static_cast<uint32_t>(file.value()), 9 };
    int64_t number = Hypha::offer(raw.value(), &offered, 1);
    ASSERT_GT(number, 0);
    IPC::Encoder encoder(IPC::MessageName::IPCTester_EmptyMessage, 7);
    Vector<uint8_t> bytes(FillWith { }, 3000, 5);
    encoder.encodeSpan(bytes.span());
    bool good = false;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        auto received = decoder.decodeSpan<uint8_t>(3000);
        auto attachment = decoder.takeLastAttachment();
        struct stat status;
        good = received.size() == 3000 && std::ranges::all_of(received, [](uint8_t b) { return b == 5; })
            && attachment && !fstat(attachment->value(), &status) && status.st_size == 64;
        return true;
    });
    uint8_t rights[] = { 9 };
    auto body = encoder.span();
    put({ First, 1, number, body.size() }, rights, body.first(1));
    size_t sent = 1;
    for (size_t part : { 1, 7, 1000, 1, 1999 }) {
        put({ Further, 0, 0, 0 }, { }, body.subspan(sent, part));
        sent += part;
        WTF::sleep(1_ms);
    }
    EXPECT_EQ(b()->pendingMessageCountForTesting(), 0u);
    put({ Further, 0, 0, 0 }, { }, body.subspan(sent));
    EXPECT_TRUE(runUntil([&] { return good; }));
}

// What a sender only announces takes no memory.
TEST_F(RawEndTest, NoMemoryInAdvance)
{
    auto body = goodBody(2);
    size_t before = mallinfo2().hblkhd;
    static_assert(100 * MB < unreceivedLimitOfAll);
    put({ First, 0, 0, 100 * MB }, { }, body.span());
    WTF::sleep(50_ms);
    EXPECT_LT(mallinfo2().hblkhd, before + (1 << 20));
    EXPECT_TRUE(b()->isValid());
}

// The client is told, and nothing that came after it is received: each would leave something behind here.
TEST_F(RawEndTest, FlagThatTheNameMayNotHave)
{
    OtherConnection other;
    auto putRefused = [](RawEnd& end, auto flag) {
        IPC::Encoder encoder(IPC::MessageName::IPCTester_EmptyMessage, 2);
        encoder.setShouldDispatchMessageWhenWaitingForSyncReply(flag);
        end.putGood(1);
        for (int i = 0; i < 3; ++i)
            end.put({ First, 0, 0, encoder.span().size() }, { }, encoder.span());
        end.putGood(3);
    };
    {
        HeldQueue queue { *b() }, otherQueue { *other.connection };
        putRefused(*this, IPC::ShouldDispatchWhenWaitingForSyncReply::Yes);
        putRefused(other, IPC::ShouldDispatchWhenWaitingForSyncReply::YesDuringUnboundedIPC);
        queue.go();
        otherQueue.go();
    }
    EXPECT_TRUE(sleepUntil([&] { return !b()->isValid() && !other.connection->isValid(); }));
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose() && other.client->gotDidClose(); }));
    for (MockConnectionClient* client : { &bClient(), other.client.ptr() }) {
        EXPECT_EQ(client->takeMessages().size(), 1u);
        EXPECT_EQ(client->takeInvalidMessages().size(), 1u);
    }
}

TEST_F(RawEndTest, RightsWithoutAnOffer) { putGood(1); uint8_t rights[] = { 9 }; auto body = goodBody(2); put({ First, 1, 0, body.size() }, rights, body.span()); EXPECT_TRUE(isClosedWithin(1_s)); /* before anyone receives it */ expectEnd(); }
TEST_F(RawEndTest, AnOfferWithoutRights) { putGood(1); auto body = goodBody(2); put({ First, 0, 77, body.size() }, { }, body.span()); expectEnd(); }
TEST_F(RawEndTest, RightsNobodySends) { putGood(1); uint8_t rights[] = { 0xff }; auto body = goodBody(2); put({ First, 1, 77, body.size() }, rights, body.span()); expectEnd(); }

// A message whose offer is gone is the last one: what follows may rest on it.
TEST_F(RawEndTest, OfferThatIsGone)
{
    auto body = goodBody(2);
    uint8_t rights[] = { 9 };
    putGood(1);
    put({ First, 1, 123456, body.size() }, rights, body.span());
    putGood(3);
    expectEnd();
}

// A sender that closes with files offered finishes what it began, says that it is closing, and waits
// for the other side, whatever that one still sends.
TEST_F(RawEndTest, ClosingWaitsForTheOtherSide)
{
    size_t before = openDescriptors();
    // Message by message until one is stuck behind another that found no room: that one was begun.
    size_t sent = 0;
    do {
        sendFile(*b(), ++sent);
        ensureConnectionWorkQueueEmpty(*b());
    } while (b()->flushSentMessages(10_ms) == IPC::Error::NoError);
    auto start = MonotonicTime::now();
    b()->invalidate();
    ensureConnectionWorkQueueEmpty(*b());
    EXPECT_LT(MonotonicTime::now() - start, 1_s);
    for (uint64_t i = 0; i < 3000; ++i)
        putGood(i);

    size_t messages = 0;
    Header header;
    while (true) {
        std::array<uint8_t, 65536> bytes;
        ssize_t size = read(raw.value(), bytes.data(), bytes.size());
        ASSERT_GE(size, static_cast<ssize_t>(sizeof(Header)));
        memcpySpan(asMutableByteSpan(header), std::span<const uint8_t> { bytes }.first(sizeof(Header)));
        if (size == sizeof(Header))
            break;
        ++messages;
        ASSERT_EQ(header.attachmentCount, 1u);
        Hypha::ClaimedFile file { Hypha::KindWaterhole, 9, 1 << 20, 0, 0 };
        ASSERT_EQ(Hypha::claim(raw.value(), header.offerNumber, &file, 1), 0) << messages;
        close(file.fileDescriptor);
    }
    EXPECT_GT(messages, 5u);
    EXPECT_EQ(messages, sent);
    EXPECT_EQ(header.part, static_cast<uint32_t>(Closing));
    struct pollfd p { raw.value(), 0, 0 };
    EXPECT_EQ(poll(&p, 1, 20), 0);
    raw = { };
    EXPECT_TRUE(runUntil([&] { return openDescriptors() <= before - 2; }, 5_s));
}

// A sender that goes on for ever costs the side that is closing next to nothing.
TEST_F(RawEndTest, ClosingReadsSlowly)
{
    sendFile(*b(), 1);
    ensureConnectionWorkQueueEmpty(*b());
    b()->invalidate();
    ensureConnectionWorkQueueEmpty(*b());
    ASSERT_EQ(fcntl(raw.value(), F_SETFL, O_NONBLOCK), 0);
    auto message = goodMessage(1);
    size_t sent = 0;
    for (auto end = MonotonicTime::now() + 500_ms; MonotonicTime::now() < end; )
        sent += write(raw.value(), message.span().data(), message.size()) > 0;
    EXPECT_GT(sent, 200u);
    EXPECT_LT(sent, 10000u);
}

// Also when its queue is empty after every message.
TEST_F(RawEndTest, ClosingReadsOneByOneSlowly)
{
    sendFile(*b(), 1);
    ensureConnectionWorkQueueEmpty(*b());
    b()->invalidate();
    ensureConnectionWorkQueueEmpty(*b());
    auto message = goodMessage(1);
    size_t sent = 0;
    for (auto end = MonotonicTime::now() + 500_ms; MonotonicTime::now() < end; ) {
        int unread = 0;
        ASSERT_EQ(ioctl(raw.value(), TIOCOUTQ, &unread), 0);
        if (!unread)
            sent += write(raw.value(), message.span().data(), message.size()) > 0;
    }
    EXPECT_GT(sent, 5u);
    EXPECT_LT(sent, 200u);
}

// The other side holds its end for ever, claims nothing and says nothing.
TEST_F(RawEndTest, ClosingEnds)
{
    sendFile(*b(), 1);
    b()->invalidate();
    WTF::sleep(longestWait / 2);
    struct pollfd p { raw.value(), 0, 0 };
    EXPECT_EQ(poll(&p, 1, 0), 0);
    EXPECT_EQ(poll(&p, 1, 2 * longestWait.milliseconds()), 1);
}

// It holds many of them.
TEST_F(RawEndTest, ClosingEndsSoonerForMany)
{
    std::array<OtherConnection, 40> others;
    for (auto& other : others) {
        sendFile(*other.connection, 1);
        other.connection->invalidate();
        ensureConnectionWorkQueueEmpty(*other.connection);
    }
    WTF::sleep(longestWait / 4);
    for (unsigned i = 0; i < others.size(); ++i)
        EXPECT_EQ(others[i].isClosedWithin(0_s), i < 8) << i; // the oldest
}

// Those that have closed are not among them.
TEST_F(RawEndTest, ClosingLeavesOthersTheirTime)
{
    OtherConnection slow;
    sendFile(*slow.connection, 1);
    slow.connection->invalidate();
    ensureConnectionWorkQueueEmpty(*slow.connection);
    for (unsigned i = 0; i < 40; ++i) {
        OtherConnection other;
        sendFile(*other.connection, 1);
        other.connection->invalidate();
        ensureConnectionWorkQueueEmpty(*other.connection);
        other.raw = { };
        size_t waiting = waitingFiles();
        EXPECT_TRUE(sleepUntil([&] { ensureConnectionWorkQueueEmpty(*other.connection); return waitingFiles() <= waiting; }));
        WTF::sleep(1_ms);
    }
    EXPECT_FALSE(slow.isClosedWithin(0_s));
}

// A thread that is not through with a message, and so holds the end, does not keep the other side waiting.
TEST_F(RawEndTest, ClosingIsSaidWhileAnotherThreadIsBusy)
{
    Ref receiver = QueueReceiver::create(*b());
    BinarySemaphore isInside, go;
    receiver->whileHandling = [&](IPC::Connection&) {
        isInside.signal();
        go.wait();
    };
    putFile(1);
    EXPECT_TRUE(isInside.waitFor(waitTime));
    b()->invalidate();
    ensureConnectionWorkQueueEmpty(*b());
    Header header { };
    struct pollfd end { raw.value(), POLLIN, 0 };
    EXPECT_EQ(poll(&end, 1, 1000), 1);
    EXPECT_EQ(end.revents, POLLIN);
    if (end.revents == POLLIN)
        EXPECT_EQ(read(raw.value(), &header, sizeof(header)), static_cast<ssize_t>(sizeof(header)));
    EXPECT_EQ(header.part, static_cast<uint32_t>(Closing));
    go.signal();
    receiver->finish();
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// The other side sends its own end of the connection here, and is gone before anyone receives it.
class RawEndOwnEndTest : public RawEndTest, public testing::WithParamInterface<bool> { };
TEST_P(RawEndOwnEndTest, OwnEndInAMessageNobodyReceives)
{
    // The connections of a thread share what waits for a synchronous reply, and it goes with the last one.
    OtherConnection other;
    size_t before = openDescriptors();
    bool isThrottled = GetParam();
    if (isThrottled)
        b()->enableIncomingMessagesThrottling();
    sendFile(*b(), 1);
    Hypha::OfferedFile offered { static_cast<uint32_t>(raw.value()), 11 };
    int64_t number = Hypha::offer(raw.value(), &offered, 1);
    ASSERT_GT(number, 0);
    // Without throttling, a message that a thread waiting for a reply would receive.
    IPC::Encoder encoder(isThrottled ? IPC::MessageName::IPCTester_EmptyMessage : IPC::MessageName::WrappedAsyncMessageForTesting, 1);
    if (!isThrottled) {
        encoder.setShouldDispatchMessageWhenWaitingForSyncReply(IPC::ShouldDispatchWhenWaitingForSyncReply::Yes);
        encoder << static_cast<uint64_t>(5);
    }
    uint8_t rights[] = { 11 };
    put({ First, 1, number, encoder.span().size() }, rights, encoder.span());
    WTF::sleep(50_ms);
    raw = { };
    b()->invalidate();
    // This thread may have other work, so what is to be done runs without its loop.
    EXPECT_TRUE(sleepUntil([&] { return openDescriptors() <= before - 2; }, longestWait / 2));
}
INSTANTIATE_TEST_SUITE_P(Throttled, RawEndOwnEndTest, testing::Bool());

// Someone who breaks the rules is not waited for.
TEST_F(RawEndTest, ClosesAtOnceOnAnInvalidMessage)
{
    sendFile(*b(), 1);
    WTF::sleep(10_ms);
    putGood(1);
    ASSERT_EQ(write(raw.value(), "abc", 3), 3);
    expectEnd();
}

// The rights are the offer's own, but without the one to send the file on.
TEST_F(RawEndTest, RightsWithoutTransfer)
{
    auto memory = WebCore::SharedMemory::allocate(64);
    auto file = memory->createHandle(WebCore::SharedMemory::Protection::ReadOnly)->releaseHandle();
    Hypha::OfferedFile offered { static_cast<uint32_t>(file.value()), 9 };
    int64_t number = Hypha::offer(raw.value(), &offered, 1);
    ASSERT_GT(number, 0);
    putGood(1);
    uint8_t rights[] = { 1 };
    auto body = goodBody(2);
    put({ First, 1, number, body.size() }, rights, body.span());
    expectEnd();
}

// A sender that never pauses cannot keep the queue's other work waiting.
TEST_F(RawEndTest, OtherWorkRunsBetweenMessages)
{
    bClient().setAsyncMessageHandler([](IPC::Connection&, IPC::Decoder&) { return true; });
    BinarySemaphore isHeld, go, isDone;
    size_t count = 0;
    b()->dispatchOnReceiveQueueForTesting([&] {
        isHeld.signal();
        go.wait();
        b()->dispatchOnReceiveQueueForTesting([&] {
            count = b()->pendingMessageCountForTesting();
            isDone.signal();
        });
    });
    isHeld.wait();
    for (uint64_t i = 0; i < 150; ++i)
        putGood(i);
    go.signal();
    isDone.wait();
    EXPECT_GT(count, 0u);
    EXPECT_LE(count, 64u);
}

// Without files offered there is nothing to wait for.
TEST_F(RawEndTest, ClosesAtOnceWithoutFiles)
{
    b()->send(MockTestMessage1 { }, 5);
    b()->invalidate();
    struct pollfd p { raw.value(), 0, 0 };
    EXPECT_EQ(poll(&p, 1, 1000), 1);
}

// More rights than the offer has, and a count that is not the offer's.
TEST_F(RawEndTest, ClaimThatFails)
{
    auto memory = WebCore::SharedMemory::allocate(64);
    auto handle = memory->createHandle(WebCore::SharedMemory::Protection::ReadOnly);
    auto file = handle->releaseHandle();
    Hypha::OfferedFile offered { static_cast<uint32_t>(file.value()), 9 };
    int64_t number = Hypha::offer(raw.value(), &offered, 1);
    ASSERT_GT(number, 0);
    putGood(1);
    uint8_t rights[] = { 11 };
    auto body = goodBody(2);
    put({ First, 1, number, body.size() }, rights, body.span());
    expectEnd();
}

// The side that made the connection leaves files with their sender until it receives the message.
TEST_F(RawEndTest, FilesStayWithTheirSender)
{
    uint64_t got = 0;
    bool good = true;
    takeRawFiles(got, good);
    for (uint64_t i = 1; i <= 500; ++i)
        putFile(i);
    EXPECT_TRUE(waitForPending(*b(), 500));
    EXPECT_EQ(waitingFiles(), 500u);
    EXPECT_TRUE(runUntil([&] { return got == 500; }));
    EXPECT_TRUE(good);
    EXPECT_EQ(waitingFiles(), 0u);
}

// So what many send at once needs no more room than one message does.
TEST_F(RawEndTest, FilesOfManyNeedLittleRoom)
{
    g_mostClaimedFiles = 260;
    std::array<OtherConnection, 4> others;
    size_t got = 0;
    for (auto& other : others) {
        other.client->setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder&) { return !!++got; });
        other.putFile(1, IPC::MessageName::IPCTester_EmptyMessage, 254);
    }
    EXPECT_TRUE(sleepUntil([&] { return std::ranges::all_of(others, [](auto& other) { return other.connection->pendingMessageCountForTesting() == 1; }); }));
    auto start = MonotonicTime::now();
    EXPECT_TRUE(runUntil([&] { return got == 4; }));
    EXPECT_LT(MonotonicTime::now() - start, longestWait / 2);
}

// Files that nobody receives go back, so their sender can offer more than an end has room for. That
// needs no room here. These come with replies that nobody waits for.
TEST_F(RawEndTest, UnreceivedFilesGoBack)
{
    g_claimsToRefuse = always;
    for (uint64_t i = 1; i <= 1500 && !HasFatalFailure(); ++i)
        putFile(i, IPC::MessageName::SyncMessageReply);
    EXPECT_TRUE(sleepUntil([&] { return !waitingFiles(); }));
}

// What a closing connection reads goes nowhere, so what another thread is still at does not hold it up.
TEST_F(RawEndTest, ClosingReadsOn)
{
    Ref receiver = QueueReceiver::create(*b(), QueueReceiver::Files::No);
    BinarySemaphore isInside, go;
    receiver->whileHandling = [&](IPC::Connection&) {
        isInside.signal();
        go.wait();
    };
    EXPECT_TRUE(putLarge(1, unreceivedLimit + 1));
    EXPECT_TRUE(isInside.waitFor(waitTime));
    sendFile(*b(), 1);
    ensureConnectionWorkQueueEmpty(*b());
    b()->invalidate();
    ensureConnectionWorkQueueEmpty(*b());
    put({ Closing, 0, 0, 0 });
    EXPECT_TRUE(isClosedWithin(longestWait / 2));
    go.signal();
    receiver->finish();
    EXPECT_EQ(receiver->got, 1u);
    EXPECT_TRUE(receiver->isGood);
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// What the receiver waits for may be behind the messages that it does not receive while it waits.
TEST_F(RawEndTest, WaitsForAMessageFarBehind)
{
    Ref peer = Thread::create("peer"_s, [&] {
        for (uint64_t i = 1; i <= 40; ++i)
            putLarge(i, 1 << 20);
        putGood(500);
    });
    EXPECT_EQ(b()->waitForAndDispatchImmediately<MockTestMessage1>(500, waitTime), IPC::Error::NoError);
    EXPECT_EQ(bClient().takeMessages().size(), 1u);
    peer->waitForCompletion();
}

// Attachments without a file cost their sender a byte each, and more here. So does a message with nothing in it.
class RawEndSmallTest : public RawEndTest, public testing::WithParamInterface<size_t> { };
TEST_P(RawEndSmallTest, SmallMessagesCount)
{
    constexpr size_t count = 20000;
    const size_t most = unreceivedLimit / (bytesOfMessage + GetParam() * sizeof(IPC::Attachment)) + 1;
    ASSERT_LT(most, count * 9 / 10);
    Ref peer = Thread::create("peer"_s, [&] {
        Vector<uint8_t> none(FillWith { }, GetParam(), 0);
        for (uint64_t i = 1; i <= count && !HasFatalFailure(); ++i) {
            auto body = goodBody(i);
            put({ First, static_cast<uint32_t>(none.size()), 0, body.size() }, none.span(), body.span());
        }
    });
    EXPECT_TRUE(sleepUntil([&] { return b()->pendingMessageCountForTesting() > most / 2; }));
    for (size_t before = 0; before != b()->pendingMessageCountForTesting(); WTF::sleep(200_ms))
        before = b()->pendingMessageCountForTesting();
    EXPECT_LE(b()->pendingMessageCountForTesting(), most);
    size_t got = 0;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder&) { return !!++got; });
    EXPECT_TRUE(runUntil([&] { return got == count; }));
    peer->waitForCompletion();
}
INSTANTIATE_TEST_SUITE_P(Attachments, RawEndSmallTest, testing::Values(0, 254));

// Who began large messages and stopped is in the way of the others, however many they are.
TEST_F(RawEndTest, StoppedMessageEndsWhenAllHoldTooMuch)
{
    // The one that goes on has the most when it is too much.
    static_assert((45 + 40 + 33) * MB < unreceivedLimitOfAll && (40 + 80) * MB < unreceivedLimitOfAll && (45 + 40 + 64) * MB > unreceivedLimitOfAll);
    OtherConnection larger, smaller;
    EXPECT_TRUE(larger.putLarge(1, 45 << 20, 1));
    EXPECT_TRUE(smaller.putLarge(1, 40 << 20, 1));
    WTF::sleep(longestWait * 1.1);
    EXPECT_TRUE(putLarge(1, 80 << 20));
    EXPECT_TRUE(runUntil([&] { return bClient().takeMessages().size() == 1; }));
    EXPECT_TRUE(runUntil([&] { return larger.client->gotDidClose(); }));
    EXPECT_TRUE(b()->isValid());
    EXPECT_TRUE(smaller.connection->isValid());
}

// Nobody ends because many send much at once. They take turns, also while this thread is busy, and what is
// here then stays within bounds.
TEST_F(RawEndTest, LargeMessagesTakeTurns)
{
    constexpr size_t size = 30 << 20;
    std::array<OtherConnection, 16> others;
    Vector<Ref<Thread>> peers;
    size_t got = 0;
    for (auto& other : others) {
        other.client->setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder&) { return !!++got; });
        peers.append(Thread::create("peer"_s, [&other] { other.putLarge(1, size); }));
    }
    size_t most = 0;
    // For longer than one may take that stops.
    for (auto end = MonotonicTime::now() + longestWait * 1.3; MonotonicTime::now() < end; WTF::sleep(5_ms)) {
        size_t bytes = 0;
        for (auto& other : others)
            bytes += other.connection->unreceivedBytesForTesting();
        most = std::max(most, bytes);
    }
    EXPECT_GT(most, unreceivedLimitOfAll / 2);
    // Each may double what it has before it is asked again. Then one is read to its end.
    EXPECT_LT(most, 2 * unreceivedLimitOfAll + unreceivedLimit + size);
    EXPECT_TRUE(runUntil([&] { return got == others.size(); }));
    for (auto& peer : peers)
        peer->waitForCompletion();
    for (auto& other : others)
        EXPECT_TRUE(other.connection->isValid());
}

// While a thread waits, what it waits for may be behind all that comes, so there the largest ends.
TEST_F(RawEndTest, LargestEndsWhenAThreadWaits)
{
    static_assert(80 * MB < unreceivedLimitOfAll && (80 + 60) * MB > unreceivedLimitOfAll && 90 * MB < unreceivedLimitOfAll);
    OtherConnection larger, another;
    Ref receiver = QueueReceiver::create(*larger.connection, QueueReceiver::Files::No);
    Ref taker = QueueReceiver::create(*b(), QueueReceiver::Files::No);
    receiver->hold();
    larger.giveLarge(80 << 20);
    std::optional<HeldQueue> queue;
    queue.emplace(*larger.connection);
    Ref peer = Thread::create("peer"_s, [&] {
        readRequestAndReply([&] {
            putLarge(1, 60 << 20);
            EXPECT_TRUE(sleepUntil([&] { return taker->got == 1; }));
            taker->finish();
            // What the first had sent is still here, because its own queue is busy. That does not count any more.
            EXPECT_TRUE(another.putLarge(1, 90 << 20));
            EXPECT_TRUE(waitForPending(*another.connection, 1));
            queue->go();
            // And then it goes, although the thread is busy that would have received it.
            EXPECT_TRUE(sleepUntil([&] { return larger.connection->unreceivedBytesForTesting() < 1 << 20; }, 1_s));
        });
    });
    EXPECT_TRUE(b()->sendSync(SyncTestMessage { }, 1, waitTime).succeeded());
    peer->waitForCompletion();
    EXPECT_FALSE(larger.connection->isValid());
    EXPECT_TRUE(another.connection->isValid());
    receiver->go();
    receiver->finish();
    EXPECT_EQ(receiver->got, 0u);
    larger.connection->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// This thread may be waiting for something else, and many connections could end one after another.
TEST_F(RawEndTest, WhatIsCutOffGoesAtOnce)
{
    OtherConnection larger;
    EXPECT_TRUE(larger.putLarge(1, 80 << 20));
    EXPECT_TRUE(waitForPending(*larger.connection, 1));
    bool isGone = false;
    Ref peer = Thread::create("peer"_s, [&] {
        readRequestAndReply([&] {
            putLarge(1, 60 << 20);
            isGone = waitForPending(*larger.connection, 0);
        });
    });
    EXPECT_TRUE(b()->sendSync(SyncTestMessage { }, 1, waitTime * 2).succeeded());
    peer->waitForCompletion();
    EXPECT_TRUE(isGone);
    EXPECT_TRUE(runUntil([&] { return larger.client->gotDidClose(); }));
    EXPECT_EQ(larger.client->takeMessages().size(), 0u);
}

TEST_F(RawEndTest, WaitsForAReplyFarBehind)
{
    Ref peer = Thread::create("peer"_s, [&] {
        readRequestAndReply([&] {
            for (uint64_t i = 1; i <= 40; ++i)
                putLarge(i, 1 << 20);
        });
    });
    EXPECT_TRUE(b()->sendSync(SyncTestMessage { }, 1, waitTime).succeeded());
    peer->waitForCompletion();
}

// The answer may need a message of another connection, behind those that only this thread receives.
TEST_F(RawEndTest, WaitsForAnAnswerThatNeedsAnother)
{
    OtherConnection other;
    for (uint64_t i = 1; i <= unreceivedLimit / MB; ++i)
        EXPECT_TRUE(other.putLarge(i, 1 << 20));
    EXPECT_TRUE(waitForPending(*other.connection, unreceivedLimit / MB));
    BinarySemaphore isAnswered;
    other.client->setSyncMessageHandler([&](IPC::Connection&, IPC::Decoder&, UniqueRef<IPC::Encoder>&) {
        isAnswered.signal();
        return true;
    });
    bool isAnsweredInTime = false;
    Ref peer = Thread::create("peer"_s, [&] {
        readRequestAndReply([&] {
            other.putSync(1);
            isAnsweredInTime = isAnswered.waitFor(5_s);
        });
    });
    EXPECT_TRUE(b()->sendSync(SyncTestMessage { }, 1, waitTime).succeeded());
    peer->waitForCompletion();
    EXPECT_TRUE(isAnsweredInTime);
}

// A peer may send without end what this thread does not receive while it waits.
TEST_F(RawEndTest, WaitEndsWhenTooMuchCame)
{
    Ref peer = Thread::create("peer"_s, [&] {
        for (uint64_t i = 1; i <= 200 && putLarge(i, 1 << 20); ++i) { }
    });
    auto start = MonotonicTime::now();
    EXPECT_FALSE(b()->sendSync(SyncTestMessage { }, 1, 10_s).succeeded());
    EXPECT_LT(MonotonicTime::now() - start, 9_s);
    EXPECT_FALSE(b()->isValid());
    b()->invalidate(); // The peer may still be writing.
    peer->waitForCompletion();
}

// The handler of a message that came before the reply invalidates the connection, when the reply and
// another such message are there too.
TEST_F(RawEndTest, InvalidatedBeforeItsReply)
{
    BinarySemaphore isSent;
    bClient().setSyncMessageHandler([&](IPC::Connection& connection, IPC::Decoder&, UniqueRef<IPC::Encoder>&) {
        isSent.wait();
        ensureConnectionWorkQueueEmpty(connection);
        WTF::sleep(50_ms);
        connection.invalidate();
        return true;
    });
    Ref peer = Thread::create("peer"_s, [&] {
        readRequestAndReply([&] {
            putSync(1);
            WTF::sleep(50_ms);
            putSync(2);
        });
        isSent.signal();
    });
    b()->sendSync(SyncTestMessage { }, 1, waitTime);
    EXPECT_FALSE(b()->isValid());
    peer->waitForCompletion();
}

// The files of a claim that finds no room are still there later, and nothing overtakes their message.
class RawEndClaimTest : public RawEndTest, public testing::WithParamInterface<bool> { };
TEST_P(RawEndClaimTest, ClaimWaitsForRoom)
{
    if (GetParam())
        b()->enableIncomingMessagesThrottling();
    uint64_t got = 0;
    bool good = true;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        good &= decoder.destinationID() == ++got && (got % 8 != 2 || hasItsFile(decoder));
        return true;
    });
    for (int error : { EMFILE, ENOMEM }) {
        g_refusedClaimError = error;
        g_claimsToRefuse = 7;
        uint64_t before = got;
        putGood(before + 1);
        putFile(before + 2);
        for (uint64_t i = 3; i <= 8; ++i)
            putGood(before + i);
        EXPECT_TRUE(waitForPending(*b(), 8));
        EXPECT_TRUE(runUntil([&] { return got == before + 8; }));
        EXPECT_EQ(g_claimsToRefuse, 0);
    }
    EXPECT_TRUE(good);
}

// There is room again, but the thread was busy, and the end came meanwhile.
TEST_P(RawEndClaimTest, EndComesAfterMessagesThatFoundRoom)
{
    if (GetParam())
        b()->enableIncomingMessagesThrottling();
    uint64_t got = 0;
    bool good = true;
    takeRawFiles(got, good);
    g_claimsToRefuse = 1;
    for (uint64_t i = 1; i <= 3; ++i)
        putFile(i);
    EXPECT_TRUE(waitForPending(*b(), 3));
    EXPECT_TRUE(runUntil([&] { return !g_claimsToRefuse; }));
    WTF::sleep(30_ms);
    put({ Closing, 0, 0, 0 });
    WTF::sleep(50_ms);
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_EQ(got, 3u);
    EXPECT_TRUE(good);
}
INSTANTIATE_TEST_SUITE_P(Throttled, RawEndClaimTest, testing::Bool());

// Each message has the whole time for itself.
TEST_F(RawEndTest, EachMessageWaitsForRoomByItself)
{
    uint64_t got = 0;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder&) {
        if (++got == 1)
            g_claimsToRefuse = always;
        return true;
    });
    g_claimsToRefuse = always;
    putFile(1);
    putFile(2);
    for (uint64_t i = 1; i <= 2; ++i) {
        EXPECT_FALSE(runUntil([&] { return got == i; }, longestWait * 0.6));
        g_claimsToRefuse = 0;
        EXPECT_TRUE(runUntil([&] { return got == i; }));
    }
}

// And time in which this thread did something else is not time in which there was no room.
TEST_F(RawEndTest, BusyBetweenTwoClaims)
{
    uint64_t got = 0;
    bool good = true;
    takeRawFiles(got, good);
    g_claimsToRefuse = 2;
    putFile(1);
    EXPECT_TRUE(runUntil([&] { return g_claimsToRefuse == 1; }));
    WTF::sleep(longestWait * 1.2);
    EXPECT_TRUE(runUntil([&] { return got == 1; }));
    EXPECT_TRUE(good);
}

// A message that a thread waiting for a reply would receive waits like the others when nobody waits.
class RawEndSyncClaimTest : public RawEndTest {
public:
    void SetUp() override
    {
        RawEndTest::SetUp();
        bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
            got.append(decoder.destinationID());
            return true;
        });
        bClient().setSyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder, UniqueRef<IPC::Encoder>&) {
            got.append(decoder.destinationID() > withoutFile || hasItsFile(decoder) ? decoder.destinationID() : 1000);
            return true;
        });
    }
    static constexpr auto sync = IPC::MessageName::IPCTester_SyncPing;
    static constexpr uint64_t withoutFile = 100;
    Vector<uint64_t> got;
};

TEST_F(RawEndSyncClaimTest, WaitsWithoutSleep)
{
    g_claimsToRefuse = always;
    putFile(1, sync);
    putFile(2, sync);
    putGood(3);
    EXPECT_TRUE(waitForPending(*b(), 1));
    Seconds longest;
    for (auto end = MonotonicTime::now() + 500_ms; MonotonicTime::now() < end; WTF::sleep(1_ms)) {
        auto start = MonotonicTime::now();
        RunLoop::cycle();
        longest = std::max(longest, MonotonicTime::now() - start);
    }
    EXPECT_LT(longest, 200_ms);
    EXPECT_EQ(got.size(), 0u);
    putGood(4);
    g_claimsToRefuse = 0;
    EXPECT_TRUE(runUntil([&] { return got.size() == 4; }));
    EXPECT_EQ(got, (Vector<uint64_t> { 1, 2, 3, 4 }));
}

TEST_F(RawEndSyncClaimTest, EndComesAfterIt)
{
    g_claimsToRefuse = 20;
    putFile(1, sync);
    put({ Closing, 0, 0, 0 });
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_EQ(got, (Vector<uint64_t> { 1 }));
}

// It is there for a thread that begins to wait.
TEST_F(RawEndSyncClaimTest, ReceivedByAThreadThatWaits)
{
    g_claimsToRefuse = always;
    putFile(1, sync);
    EXPECT_TRUE(runUntil([&] { return g_claimsToRefuse < always - 3; }));
    g_claimsToRefuse = 0;
    EXPECT_EQ(b()->waitForAndDispatchImmediately<MockTestMessage1>(500, 200_ms), IPC::Error::Timeout);
    EXPECT_EQ(got, (Vector<uint64_t> { 1 }));
}

// It overtakes none that waits.
TEST_F(RawEndSyncClaimTest, WaitsForThoseBeforeIt)
{
    g_claimsToRefuse = 20;
    putFile(1);
    putSync(withoutFile + 2);
    putGood(3);
    EXPECT_TRUE(runUntil([&] { return got.size() == 3; }));
    EXPECT_EQ(got, (Vector<uint64_t> { 1, withoutFile + 2, 3 }));
}

// A thread that waited has received it before its turn came again, and later ones have their turns.
TEST_F(RawEndSyncClaimTest, TurnThatFindsNothing)
{
    g_claimsToRefuse = always;
    putFile(1, sync);
    EXPECT_TRUE(runUntil([&] { return g_claimsToRefuse < always; }));
    g_claimsToRefuse = 0;
    EXPECT_EQ(b()->waitForAndDispatchImmediately<MockTestMessage1>(500, 50_ms), IPC::Error::Timeout);
    EXPECT_EQ(got.size(), 1u);
    for (uint64_t i = 2; i <= 3; ++i) {
        putSync(withoutFile + i);
        EXPECT_TRUE(runUntil([&] { return got.size() == i; }));
    }
}

// With throttling a turn is for many messages. What is left of it comes before the next one.
TEST_F(RawEndSyncClaimTest, RestOfATurnComesFirst)
{
    b()->enableIncomingMessagesThrottling();
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        got.append(decoder.destinationID());
        if (got.size() == 1)
            g_claimsToRefuse = 5;
        return true;
    });
    g_claimsToRefuse = 5;
    putFile(1);
    putFile(2);
    putGood(3);
    EXPECT_TRUE(waitForPending(*b(), 3));
    putSync(withoutFile + 4);
    EXPECT_TRUE(runUntil([&] { return got.size() == 4; }));
    EXPECT_EQ(got, (Vector<uint64_t> { 1, 2, withoutFile + 4, 3 }));
}

// Such a turn is there once, however often it was interrupted. What comes later has not all of them before it.
TEST_F(RawEndSyncClaimTest, OneTurnForManyMessages)
{
    static constexpr size_t count = 100;
    b()->enableIncomingMessagesThrottling();
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        got.append(decoder.destinationID());
        g_claimsToRefuse = 1;
        return true;
    });
    for (uint64_t i = 1; i <= count; ++i)
        putFile(i);
    EXPECT_TRUE(waitForPending(*b(), count));
    EXPECT_TRUE(runUntil([&] { return got.size() == count; }));
    putSync(withoutFile + 1);
    WTF::sleep(50_ms);
    for (int i = 0; i < 10; ++i)
        RunLoop::cycle();
    EXPECT_EQ(got.size(), count + 1);
}

// Another connection of the same thread does not wait for it.
TEST_F(RawEndSyncClaimTest, OthersDoNotWait)
{
    OtherConnection other;
    uint64_t gotOther = 0;
    other.client->setSyncMessageHandler([&](IPC::Connection&, IPC::Decoder&, UniqueRef<IPC::Encoder>&) { return !!++gotOther; });
    g_claimsToRefuse = always;
    putFile(1, sync);
    EXPECT_TRUE(runUntil([&] { return g_claimsToRefuse < always; }));
    other.putSync(1);
    EXPECT_TRUE(runUntil([&] { return gotOther == 1; }, longestWait * 0.4));
    EXPECT_EQ(got.size(), 0u);
    g_claimsToRefuse = 0;
    EXPECT_TRUE(runUntil([&] { return got.size() == 1; }));
}

// The handler of a message that has waited may run the run loop for the one behind it.
TEST_F(RawEndTest, NextTurnInsideAHandler)
{
    uint64_t got = 0;
    bool isInside = false;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder&) {
        if (++got == 1)
            isInside = runUntil([&] { return got == 2; }, 1_s);
        return true;
    });
    g_claimsToRefuse = 3;
    putFile(1);
    putGood(2);
    EXPECT_TRUE(waitForPending(*b(), 2));
    EXPECT_TRUE(runUntil([&] { return got == 2; }));
    EXPECT_TRUE(isInside);
}

// Another thread is not through with a message, and has the room that this one needs.
TEST_F(RawEndTest, RoomOfAMessageThatIsBeingHandled)
{
    OtherConnection other;
    Ref receiver = QueueReceiver::create(*other.connection);
    bool isHandled = false;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder&) {
        g_claimsToRefuse = always;
        other.putFile(1);
        WTF::sleep(longestWait * 0.7);
        g_claimsToRefuse = 0;
        return isHandled = true;
    });
    putFile(1);
    EXPECT_TRUE(runUntil([&] { return isHandled; }));
    EXPECT_TRUE(sleepUntil([&] { return receiver->got == 1; }, longestWait));
    EXPECT_TRUE(receiver->isGood);
    EXPECT_TRUE(other.connection->isValid());
    other.connection->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// A thread waits for a reply that is behind a file for which there is no room, because of one that it has
// yet to receive itself.
TEST_F(HyphaConnectionTest, ReplyBehindAFileWithoutRoom)
{
    MadeElsewhere maker;
    g_mostClaimedFiles = 1;
    Ref peer = Thread::create("peer"_s, [&] {
        maker.readRequestAndReply([&] {
            maker.putFile(1);
            maker.putFile(2);
        });
    });
    EXPECT_TRUE(maker.connection->sendSync(SyncTestMessage { }, 1, waitTime).succeeded());
    peer->waitForCompletion();
    EXPECT_TRUE(runUntil([&] { return maker.got == 2; }));
    EXPECT_TRUE(maker.good);
}

// The reply has a file itself. Those before it, however many or large they are, leave room for that one.
struct FilesAhead {
    uint64_t count;
    size_t size, mostClaimedFiles, mostClaimedBytes;
};
class HyphaFilesAheadTest : public HyphaConnectionTest, public testing::WithParamInterface<FilesAhead> { };
TEST_P(HyphaFilesAheadTest, ReplyWithAFileBehindThem)
{
    MadeElsewhere maker;
    auto files = GetParam();
    g_mostClaimedFiles = files.mostClaimedFiles;
    g_mostClaimedBytes = files.mostClaimedBytes;
    auto putThem = [&] {
        for (uint64_t i = 1; i <= files.count; ++i)
            maker.putFile(i, IPC::MessageName::IPCTester_EmptyMessage, 1, RawEnd::Offer::Stays, files.size);
    };
    // What was claimed early and is received now makes room for others.
    for (int i = 0; i < 2; ++i) {
        Ref peer = Thread::create("peer"_s, [&] {
            auto request = maker.readSyncRequest();
            putThem();
            maker.putFileReply(request, IPC::MessageName::SyncMessageReply);
        });
        {
            auto result = maker.connection->sendSync(SyncTestMessageForAFile { }, 1, waitTime);
            EXPECT_TRUE(result.succeeded() && RawEnd::isFileOfAReply(std::get<0>(result.takeReply())));
        }
        peer->waitForCompletion();
        EXPECT_GT(waitingFiles(), 0u);
        EXPECT_LT(waitingFiles(), files.count);
        EXPECT_TRUE(runUntil([&] { return maker.got == files.count; }));
        EXPECT_TRUE(maker.good);
        maker.got = 0;
    }
}
INSTANTIATE_TEST_SUITE_P(Files, HyphaFilesAheadTest, testing::Values(FilesAhead { 300, 64, 260, SIZE_MAX }, FilesAhead { 3, 20 * MB, SIZE_MAX, 40 * MB }));

// A reply rests on what was sent before it, and that is lost.
TEST_F(RawEndTest, ReplyBehindALostMessage)
{
    Ref peer = Thread::create("peer"_s, [&] {
        std::optional<HeldQueue> queue;
        readRequestAndReply([&] {
            queue.emplace(*b());
            putFile(1, IPC::MessageName::IPCTester_SyncPing, 1, Offer::IsGone);
        });
        queue->go();
    });
    EXPECT_FALSE(b()->sendSync(SyncTestMessage { }, 1, waitTime).succeeded());
    peer->waitForCompletion();
    EXPECT_EQ(bClient().takeMessages().size(), 0u);
}

// The same for a reply that its sender did not wait for from the beginning.
TEST_F(RawEndSyncClaimTest, WaitsForAReplyBehindALostMessage)
{
    Vector<uint64_t> replies;
    auto request = b()->sendWithAsyncReply(AsyncTestMessage { }, [&](uint64_t reply) { replies.append(reply); }, 1);
    EXPECT_EQ(readAsyncRequest(), request->toUInt64());
    HeldQueue queue { *b() };
    Ref peer = Thread::create("peer"_s, [&] {
        WTF::sleep(50_ms);
        putFile(1, sync, 1, Offer::IsGone);
        putAsyncReply(request->toUInt64(), 7);
        queue.go();
    });
    EXPECT_EQ(b()->waitForAsyncReplyAndDispatchImmediately<AsyncTestMessage>(*request, waitTime), IPC::Error::InvalidConnection);
    peer->waitForCompletion();
    EXPECT_TRUE(runUntil([&] { return replies.size(); }));
    EXPECT_EQ(replies, (Vector<uint64_t> { 0 }));
    EXPECT_EQ(got.size(), 0u);
}

// Nobody has received a message that is lost, so whoever waits for it is not told that it was dispatched.
TEST_F(RawEndSyncClaimTest, WaitsForALostMessage)
{
    g_claimsToRefuse = always;
    putFile(1, sync);
    EXPECT_TRUE(runUntil([&] { return g_claimsToRefuse < always; }));
    EXPECT_EQ(b()->waitForAndDispatchImmediately<SyncTestMessage>(1, waitTime), IPC::Error::InvalidConnection);
    EXPECT_EQ(got.size(), 0u);
}

// The files of the message that this thread is handling are none that others give back.
TEST_F(RawEndSyncClaimTest, SleepsNoLongerForItself)
{
    Seconds slept;
    bClient().setAsyncMessageHandler([&](IPC::Connection& connection, IPC::Decoder&) {
        g_claimsToRefuse = always;
        putFile(2, sync);
        WTF::sleep(50_ms);
        ensureConnectionWorkQueueEmpty(connection);
        auto start = MonotonicTime::now();
        EXPECT_EQ(connection.waitForAndDispatchImmediately<MockTestMessage1>(500, waitTime), IPC::Error::InvalidConnection);
        slept = MonotonicTime::now() - start;
        return true;
    });
    putFile(1);
    EXPECT_TRUE(runUntil([&] { return !!slept; }));
    EXPECT_GT(slept, 900_ms);
    EXPECT_LT(slept, longestWait * 0.8);
    EXPECT_EQ(got.size(), 0u);
}

// A reply whose handler does not run by way of the connection's dispatcher overtakes no message either, when it
// comes to the same thread.
class RawEndReplyTest : public RawEndTest {
public:
    enum class To : bool { Handler, Promise };
    void SetUp() override
    {
        RawEndTest::SetUp();
        bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
            got.append(decoder.destinationID());
            return true;
        });
    }
    // Which request it is, for the other side. A reply that did not come is a 0.
    template<typename Message, typename Receive> static uint64_t ask(IPC::Connection& connection, RawEnd& otherSide, To to, GuaranteedSerialFunctionDispatcher& thread, Receive&& receive)
    {
        using Value = std::tuple_element_t<0, typename Message::ReplyArguments>;
        if (to == To::Promise)
            connection.sendWithPromisedReply(Message { }, 1)->whenSettled(thread, [receive](auto&& result) mutable { receive(result ? Value { WTF::move(*result) } : Value { }); });
        else
            connection.sendWithAsyncReplyOnDispatcher(Message { }, thread, std::forward<Receive>(receive), 1);
        return otherSide.readAsyncRequest();
    }
    template<typename Message, typename Receive> uint64_t ask(To to, GuaranteedSerialFunctionDispatcher& thread, Receive&& receive)
    {
        return ask<Message>(*b(), *this, to, thread, std::forward<Receive>(receive));
    }
    uint64_t ask(To to)
    {
        return ask<AsyncTestMessage>(to, RunLoop::mainSingleton(), [this](uint64_t value) { got.append(value); });
    }
    Vector<uint64_t> got;
};
class RawEndEachReplyTest : public RawEndReplyTest, public testing::WithParamInterface<RawEndReplyTest::To> { };

TEST_P(RawEndEachReplyTest, DoesNotOvertake)
{
    auto first = ask(GetParam()), second = ask(GetParam());
    g_claimsToRefuse = 20;
    putFile(1);
    putAsyncReply(first, 7);
    putAsyncReply(second, 8);
    putGood(2);
    put({ Closing, 0, 0, 0 });
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_EQ(g_claimsToRefuse, 0);
    EXPECT_EQ(got, (Vector<uint64_t> { 1, 7, 8, 2 }));
}

TEST_P(RawEndEachReplyTest, AfterALostMessage)
{
    auto request = ask(GetParam());
    {
        HeldQueue queue { *b() };
        putFile(1, IPC::MessageName::IPCTester_EmptyMessage, 1, Offer::IsGone);
        putAsyncReply(request, 7);
        queue.go();
    }
    EXPECT_TRUE(waitForPending(*b(), 1));
    HeldQueue queue { *b() }; // Which would drop it.
    EXPECT_TRUE(runUntil([&] { return got.size(); }));
    EXPECT_EQ(got, (Vector<uint64_t> { 0 }));
    EXPECT_FALSE(b()->isValid());
    queue.go();
}

// Its thread waits for room without sleep.
TEST_P(RawEndEachReplyTest, HasItsFile)
{
    auto request = ask<AsyncTestMessageForAFile>(GetParam(), RunLoop::mainSingleton(), [this](MaybeFile&& file) { got.append(isFileOfAReply(WTF::move(file))); });
    g_claimsToRefuse = always;
    putFileReply(request, AsyncTestMessage::asyncMessageReplyName());
    EXPECT_FALSE(runUntil([&] { return got.size(); }, longestWait * 0.65));
    EXPECT_LT(g_claimsToRefuse, always - 3);
    g_claimsToRefuse = 0;
    EXPECT_TRUE(runUntil([&] { return got.size(); }));
    EXPECT_EQ(got, (Vector<uint64_t> { 1 }));
}

TEST_P(RawEndEachReplyTest, NeverHasItsFile)
{
    auto request = ask<AsyncTestMessageForAFile>(GetParam(), RunLoop::mainSingleton(), [this](MaybeFile&& file) { got.append(!!file); });
    g_claimsToRefuse = always;
    putFileReply(request, AsyncTestMessage::asyncMessageReplyName());
    EXPECT_TRUE(runUntil([&] { return got.size(); }, longestWait * 3));
    EXPECT_EQ(got, (Vector<uint64_t> { 0 }));
    EXPECT_FALSE(b()->isValid());
}

// The handler of a message before it may run the loop for it.
TEST_P(RawEndEachReplyTest, InsideAHandler)
{
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        got.append(decoder.destinationID());
        if (got.size() == 1)
            EXPECT_TRUE(runUntil([&] { return got.size() == 2; }, waitTime / 4));
        return true;
    });
    auto request = ask(GetParam());
    g_claimsToRefuse = 20;
    putFile(1);
    putAsyncReply(request, 7);
    putGood(2);
    EXPECT_TRUE(runUntil([&] { return got.size() == 3; }));
    EXPECT_EQ(got, (Vector<uint64_t> { 1, 7, 2 }));
}

// It is refused like any other message.
TEST_P(RawEndEachReplyTest, CannotBeDecoded)
{
    auto request = ask(GetParam());
    putReplyWithoutAValue(request);
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    EXPECT_EQ(got, (Vector<uint64_t> { 0 }));
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 1u);
    EXPECT_TRUE(isClosedWithin(1_s));
}

// Cancelled, and not while this side is still invalidating the connection.
TEST_P(RawEndEachReplyTest, InvalidatedWhileItWaits)
{
    auto request = ask(GetParam());
    g_claimsToRefuse = always;
    putFile(1);
    EXPECT_TRUE(runUntil([&] { return g_claimsToRefuse < always; }));
    putAsyncReply(request, 7);
    EXPECT_FALSE(runUntil([&] { return got.size(); }, 50_ms));
    b()->invalidate();
    EXPECT_EQ(got.size(), 0u);
    EXPECT_TRUE(runUntil([&] { return got.size(); }, waitTime / 4));
    EXPECT_EQ(got, (Vector<uint64_t> { 0 }));
}

// Without the message before it, it means something else.
TEST_P(RawEndEachReplyTest, InvalidatedAfterTheOtherSideClosed)
{
    auto request = ask(GetParam());
    g_claimsToRefuse = always;
    putFile(1);
    EXPECT_TRUE(runUntil([&] { return g_claimsToRefuse < always; }));
    putAsyncReply(request, 7);
    EXPECT_FALSE(runUntil([&] { return got.size(); }, 50_ms));
    put({ Closing, 0, 0, 0 });
    EXPECT_TRUE(sleepUntil([&] { return !b()->isValid(); }));
    b()->invalidate();
    EXPECT_TRUE(runUntil([&] { return got.size(); }, waitTime / 4));
    EXPECT_EQ(got, (Vector<uint64_t> { 0 }));
}

// But a reply that came in its order stays, however late somebody asks for it.
TEST_F(RawEndReplyTest, PromiseAskedAfterTheEnd)
{
    auto promise = b()->sendWithPromisedReply(AsyncTestMessage { }, 1);
    auto request = readAsyncRequest();
    putGood(1);
    putAsyncReply(request, 7);
    put({ Closing, 0, 0, 0 });
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    promise->whenSettled(RunLoop::mainSingleton(), [&](auto&& result) { got.append(result ? *result : 0); });
    EXPECT_TRUE(runUntil([&] { return got.size() == 2; }));
    EXPECT_EQ(got, (Vector<uint64_t> { 1, 7 }));
}

// So it does when its turn has not come yet. One for another thread never had an order with those before it.
TEST_P(RawEndEachReplyTest, InvalidatedBeforeItsTurn)
{
    Ref queue = WorkQueue::create("Replies"_s);
    BinarySemaphore go;
    std::atomic<uint64_t> elsewhere { 0 };
    auto request = ask(GetParam());
    auto another = ask<AsyncTestMessage>(GetParam(), queue, [&](uint64_t value) { elsewhere = value + 1; });
    queue->dispatch([&] { go.wait(); });
    putGood(1);
    putAsyncReply(request, 7);
    putAsyncReply(another, 8);
    put({ Closing, 0, 0, 0 });
    EXPECT_TRUE(sleepUntil([&] { return !b()->isValid(); }));
    b()->invalidate();
    go.signal();
    EXPECT_TRUE(runUntil([&] { return got.size() && elsewhere; }));
    EXPECT_EQ(got, (Vector<uint64_t> { 0 }));
    EXPECT_EQ(elsewhere, 9u);
}

// On its way to a thread that is busy it goes with its connection, and does not come any more.
TEST_P(RawEndEachReplyTest, InvalidatedBeforeItsThreadHasIt)
{
    OtherConnection other;
    Ref queue = WorkQueue::create("Replies"_s);
    BinarySemaphore go;
    std::atomic<int> value { -1 };
    auto request = ask<AsyncTestMessage>(*other.connection, other, GetParam(), queue, [&](uint64_t reply) { value = !!reply; });
    queue->dispatch([&] { go.wait(); });
    other.giveLarge(20 << 20, request, AsyncTestMessage::asyncMessageReplyName());
    other.connection->invalidate();
    EXPECT_LT(other.connection->unreceivedBytesForTesting(), 1u << 20);
    go.signal();
    EXPECT_TRUE(sleepUntil([&] { return value >= 0; }));
    EXPECT_EQ(value, 0);
}

// It goes with its connection while its thread waits for something else, whether that has seen it before or not.
class RawEndCutOffReplyTest : public RawEndReplyTest, public testing::WithParamInterface<std::tuple<RawEndReplyTest::To, bool>> { };
TEST_P(RawEndCutOffReplyTest, CutOffWhileItWaits)
{
    static_assert(80 * MB < unreceivedLimitOfAll && (80 + 60) * MB > unreceivedLimitOfAll);
    auto [to, isPutOff] = GetParam();
    OtherConnection other;
    Vector<uint64_t> replies;
    auto request = ask<AsyncTestMessage>(*other.connection, other, to, RunLoop::mainSingleton(), [&](uint64_t value) { replies.append(value); });
    if (isPutOff) {
        g_claimsToRefuse = always;
        other.putFile(1);
        EXPECT_TRUE(runUntil([&] { return g_claimsToRefuse < always; }));
    }
    other.giveLarge(80 << 20, request, AsyncTestMessage::asyncMessageReplyName());
    if (isPutOff)
        EXPECT_FALSE(runUntil([&] { return replies.size(); }, 50_ms));
    Ref peer = Thread::create("peer"_s, [&] {
        readRequestAndReply([&] {
            putLarge(1, 60 << 20);
            EXPECT_TRUE(sleepUntil([&] { return other.connection->unreceivedBytesForTesting() < 1 << 20; }, 1_s));
        });
    });
    EXPECT_TRUE(b()->sendSync(SyncTestMessage { }, 1, waitTime).succeeded());
    peer->waitForCompletion();
    EXPECT_EQ(replies.size(), 0u);
    EXPECT_TRUE(runUntil([&] { return replies.size(); }));
    EXPECT_EQ(replies, (Vector<uint64_t> { 0 }));
}
INSTANTIATE_TEST_SUITE_P(Each, RawEndCutOffReplyTest, testing::Combine(testing::Values(RawEndReplyTest::To::Handler, RawEndReplyTest::To::Promise), testing::Bool()));

TEST_P(RawEndEachReplyTest, HasItsFileOnAnotherThread)
{
    Ref queue = WorkQueue::create("Replies"_s);
    std::atomic<int> value { -1 };
    auto request = ask<AsyncTestMessageForAFile>(GetParam(), queue, [&value](MaybeFile&& file) { value = isFileOfAReply(WTF::move(file)); });
    g_claimsToRefuse = 3;
    putFileReply(request, AsyncTestMessage::asyncMessageReplyName());
    EXPECT_TRUE(sleepUntil([&] { return value >= 0; }));
    EXPECT_EQ(value, 1);
    EXPECT_EQ(g_claimsToRefuse, 0);
}

// Another thread gets it at once. The one that would receive the message may be waiting for this reply, and
// nobody here can know.
TEST_P(RawEndEachReplyTest, OnAnotherThreadWaitsForNoMessage)
{
    Ref queue = WorkQueue::create("Replies"_s);
    std::atomic<uint64_t> value { 0 };
    auto request = ask<AsyncTestMessage>(GetParam(), queue, [&value](uint64_t reply) { value = reply; });
    g_claimsToRefuse = always;
    putFile(1);
    EXPECT_TRUE(runUntil([&] { return g_claimsToRefuse < always; }));
    putAsyncReply(request, 7);
    EXPECT_TRUE(sleepUntil([&] { return value == 7; }, longestWait / 4));
    EXPECT_EQ(got.size(), 0u);
    g_claimsToRefuse = 0;
    EXPECT_TRUE(runUntil([&] { return value == 7 && got.size() == 1; }));
}
INSTANTIATE_TEST_SUITE_P(Each, RawEndEachReplyTest, testing::Values(RawEndReplyTest::To::Handler, RawEndReplyTest::To::Promise));

// The handler of a message before it may want it no more.
TEST_F(RawEndReplyTest, PromiseThatIsDisconnected)
{
    Ref request = NativePromiseRequest::create();
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder& decoder) {
        got.append(decoder.destinationID());
        if (request->hasCallback())
            request->disconnect();
        return true;
    });
    b()->sendWithPromisedReply(AsyncTestMessage { }, 1)->whenSettled(RunLoop::mainSingleton(), [&](auto&&) {
        request->complete();
        got.append(7);
    })->track(request);
    auto number = readAsyncRequest();
    g_claimsToRefuse = 20;
    putFile(1);
    putAsyncReply(number, 7);
    putGood(2);
    EXPECT_TRUE(runUntil([&] { return got.size() == 2; }));
    EXPECT_EQ(got, (Vector<uint64_t> { 1, 2 }));
}

// Its reply may be here before anybody asks for it. It has its turn from then on.
TEST_F(RawEndReplyTest, PromiseAskedLate)
{
    auto promise = b()->sendWithPromisedReply(AsyncTestMessage { }, 1);
    auto request = readAsyncRequest();
    g_claimsToRefuse = always;
    putFile(1);
    putAsyncReply(request, 7);
    EXPECT_FALSE(runUntil([&] { return got.size(); }, 50_ms));
    promise->whenSettled(RunLoop::mainSingleton(), [&](auto&& result) { got.append(result ? *result : 0); });
    EXPECT_FALSE(runUntil([&] { return got.size(); }, 50_ms));
    g_claimsToRefuse = 0;
    EXPECT_TRUE(runUntil([&] { return got.size() == 2; }));
    EXPECT_EQ(got, (Vector<uint64_t> { 1, 7 }));
}

// Or nobody ever does. Then it goes with the promise.
TEST_F(RawEndReplyTest, PromiseThatNobodyAsks)
{
    {
        auto promise = b()->sendWithPromisedReply(AsyncTestMessageForAFile { }, 1);
        putFileReply(readAsyncRequest(), AsyncTestMessage::asyncMessageReplyName());
        EXPECT_TRUE(sleepUntil([&] { return b()->unreceivedBytesForTesting(); }));
        ensureConnectionWorkQueueEmpty(*b());
        EXPECT_EQ(waitingFiles(), 1u);
    }
    EXPECT_EQ(b()->unreceivedBytesForTesting(), 0u);
    EXPECT_EQ(waitingFiles(), 0u);
    EXPECT_TRUE(b()->isValid());
}

// One that is passed on to another of its kind keeps its turn.
TEST_F(RawEndReplyTest, PromiseThatIsPassedOn)
{
    AsyncTestMessage::Promise::Producer passedOn;
    passedOn.promise()->whenSettled(RunLoop::mainSingleton(), [&](auto&& result) { got.append(result ? *result : 0); });
    b()->sendWithPromisedReply(AsyncTestMessage { }, 1)->chainTo(WTF::move(passedOn));
    auto request = readAsyncRequest();
    g_claimsToRefuse = 20;
    putFile(1);
    putAsyncReply(request, 7);
    EXPECT_TRUE(runUntil([&] { return got.size() == 2; }));
    EXPECT_EQ(got, (Vector<uint64_t> { 1, 7 }));
}

// Who handles a reply may refuse it, on any thread.
TEST_F(RawEndReplyTest, RefusedByItsHandler)
{
    Ref queue = WorkQueue::create("Replies"_s);
    auto request = ask<AsyncTestMessage>(To::Handler, queue, [&](uint64_t) { b()->markCurrentlyDispatchedMessageAsInvalid("refused"_s); });
    putAsyncReply(request, 7);
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 1u);
    EXPECT_TRUE(isClosedWithin(1_s));
}

TEST_F(RawEndReplyTest, RefusedByTheFunctionOfAPromise)
{
    b()->sendWithPromisedReply(AsyncTestMessage { }, 1)->whenSettled(RunLoop::mainSingleton(), [&](auto&&) {
        b()->markCurrentlyDispatchedMessageAsInvalid("refused"_s);
    });
    putAsyncReply(readAsyncRequest(), 7);
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 1u);
    EXPECT_TRUE(isClosedWithin(1_s));
}

TEST_F(RawEndReplyTest, SyncReplyThatCannotBeDecoded)
{
    Ref peer = Thread::create("peer"_s, [&] { readRequestAndReply([] { }); });
    EXPECT_EQ(b()->sendSync(SyncTestMessageForAFile { }, 1, waitTime).error(), IPC::Error::FailedToDecodeReplyArguments);
    peer->waitForCompletion();
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 1u);
    EXPECT_TRUE(isClosedWithin(1_s));
}

// The other side may have ended, which is no fault of its message.
TEST_F(RawEndReplyTest, SyncReplyWhoseFileIsGone)
{
    Ref peer = Thread::create("peer"_s, [&] { putFileReply(readSyncRequest(), IPC::MessageName::SyncMessageReply, Offer::IsGone); });
    EXPECT_EQ(b()->sendSync(SyncTestMessageForAFile { }, 1, waitTime).error(), IPC::Error::InvalidConnection);
    peer->waitForCompletion();
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 0u);
    EXPECT_TRUE(isClosedWithin(1_s));
}

// Nobody wants its reply, so that needs no room, and nothing waits behind it.
TEST_F(RawEndReplyTest, DisconnectedOneNeedsNoRoom)
{
    Ref request = NativePromiseRequest::create();
    b()->sendWithPromisedReply(AsyncTestMessageForAFile { }, 1)->whenSettled(RunLoop::mainSingleton(), [&](auto&&) {
        got.append(7);
    })->track(request);
    auto number = readAsyncRequest();
    request->disconnect();
    g_claimsToRefuse = always;
    putFileReply(number, AsyncTestMessage::asyncMessageReplyName());
    putGood(2);
    EXPECT_TRUE(runUntil([&] { return got.size(); }, longestWait / 4));
    EXPECT_EQ(got, (Vector<uint64_t> { 2 }));
    EXPECT_EQ(g_claimsToRefuse, always);
}

TEST_F(RawEndReplyTest, WaitedForAndNotDecoded)
{
    auto id = b()->sendWithAsyncReply(AsyncTestMessage { }, [&](uint64_t value) { got.append(value); }, 1);
    putReplyWithoutAValue(readAsyncRequest());
    EXPECT_EQ(b()->waitForAsyncReplyAndDispatchImmediately<AsyncTestMessage>(*id, waitTime), IPC::Error::NoError);
    EXPECT_EQ(got, (Vector<uint64_t> { 0 }));
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 1u);
}

// Passed on to one of another kind it names no thread. Then the connection's own has the reply, and that one does
// not sleep.
TEST_F(RawEndReplyTest, PromiseWithoutAThread)
{
    int value = -1;
    NativePromise<void, IPC::Error>::Producer passedOn;
    passedOn.promise()->whenSettled(RunLoop::mainSingleton(), [&](auto&& result) { value = !!result; });
    b()->sendWithPromisedReply(AsyncTestMessageForAFile { }, 1)->chainTo(WTF::move(passedOn));
    auto request = readAsyncRequest();
    g_claimsToRefuse = always;
    putFileReply(request, AsyncTestMessage::asyncMessageReplyName());
    EXPECT_TRUE(runUntil([&] { return value >= 0; }, longestWait / 4));
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_EQ(value, 0);
}

// Every message may make this side answer, and nobody reads the answers. Then it reads no further either.
TEST_F(RawEndTest, AnswersThatNobodyReads)
{
    constexpr size_t count = 60000;
    size_t got = 0;
    bClient().setSyncMessageHandler([&](IPC::Connection&, IPC::Decoder&, UniqueRef<IPC::Encoder>&) { return !!++got; });
    Ref writer = Thread::create("writer"_s, [&] {
        for (uint64_t i = 1; i <= count && !HasFatalFailure(); ++i)
            putSync(i);
    });
    EXPECT_TRUE(runUntil([&] { return got > count / 10; }));
    for (size_t before = 0; before != got; ) {
        before = got;
        runUntil([] { return false; }, 200_ms);
    }
    EXPECT_LT(got, count);
    EXPECT_GE(b()->unsentBytesForTesting(), unsentLimit);
    EXPECT_LT(b()->unsentBytesForTesting(), unsentLimit * 2);
    Ref reader = Thread::create("reader"_s, [&] {
        std::array<uint8_t, 4096> bytes;
        for (size_t i = 0; i < count && read(raw.value(), bytes.data(), bytes.size()) > 0; ++i) { }
    });
    EXPECT_TRUE(runUntil([&] { return got == count; }));
    b()->invalidate(); // One of them may still be at it.
    writer->waitForCompletion();
    reader->waitForCompletion();
}

// Who has its own reason to refuse a message says so, and nobody receives those after it.
TEST_F(RawEndTest, MessageThatItsReceiverRefuses)
{
    OtherConnection other;
    putInvalid(1);
    putInvalid(2);
    putGood(3);
    EXPECT_TRUE(waitForPending(*b(), 1));
    IPC::Encoder encoder(IPC::MessageName::IPCTester_EmptyMessage, 1);
    encoder.setFullySynchronousModeForTesting();
    other.put({ First, 0, 0, encoder.span().size() }, { }, encoder.span());
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose() && other.client->gotDidClose(); }));
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 1u);
    EXPECT_EQ(bClient().takeMessages().size(), 0u);
    EXPECT_EQ(other.client->takeInvalidMessages().size(), 1u);
    EXPECT_TRUE(isClosedWithin(1_s));
    EXPECT_TRUE(other.isClosedWithin(1_s));
}

// What another thread has yet to receive goes when this side ends the connection.
TEST_F(RawEndTest, InvalidatedOnesDoNotCount)
{
    static_assert(110 * MB < unreceivedLimitOfAll && (110 + 40) * MB > unreceivedLimitOfAll);
    OtherConnection other;
    Ref receiver = QueueReceiver::create(*other.connection, QueueReceiver::Files::No);
    receiver->hold();
    other.giveLarge(110 << 20);
    other.connection->invalidate();
    EXPECT_LT(other.connection->unreceivedBytesForTesting(), 1u << 20);
    Ref peer = Thread::create("peer"_s, [&] { putLarge(1, 40 << 20); });
    EXPECT_TRUE(runUntil([&] { return bClient().takeMessages().size() == 1; }, waitTime / 4));
    b()->invalidate();
    peer->waitForCompletion();
    receiver->go();
    receiver->finish();
    EXPECT_EQ(receiver->got, 0u);
    other.connection->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// Its own thread may be reading at the time.
TEST_F(RawEndTest, NothingIsKeptAfterAnInvalidation)
{
    Ref receiver = QueueReceiver::create(*b(), QueueReceiver::Files::No);
    receiver->hold();
    auto message = goodMessage(1);
    for (int i = 0; i < 50; ++i) {
        OtherConnection other;
        other.connection->addWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester, receiver->queue, receiver);
        Ref writer = Thread::create("writer"_s, [&] {
            while (write(other.raw.value(), message.span().data(), message.size()) > 0) { }
        });
        EXPECT_TRUE(sleepUntil([&] { return other.connection->unreceivedBytesForTesting() > 100 * bytesOfMessage; }));
        other.connection->invalidate();
        ensureConnectionWorkQueueEmpty(*other.connection);
        EXPECT_EQ(other.connection->unreceivedBytesForTesting(), 0u);
        writer->waitForCompletion();
        other.connection->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
    }
    receiver->go();
    receiver->finish();
    EXPECT_EQ(receiver->got, 0u);
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// When the other side has closed, all that it sent is still to be received, and is here until then. Else it
// could close one connection after another, and leave as much in each.
TEST_F(RawEndTest, WhatCameBeforeTheEndCounts)
{
    OtherConnection other;
    Ref receiver = QueueReceiver::create(*other.connection, QueueReceiver::Files::No);
    receiver->hold();
    other.giveLarge(110 << 20);
    other.raw = { };
    EXPECT_TRUE(runUntil([&] { return other.client->gotDidClose(); }));
    EXPECT_GT(other.connection->unreceivedBytesForTesting(), 110u << 20);
    Ref peer = Thread::create("peer"_s, [&] { putLarge(1, 40 << 20); });
    EXPECT_FALSE(runUntil([&] { return bClient().takeMessages().size(); }, longestWait / 4));
    receiver->go();
    EXPECT_TRUE(runUntil([&] { return bClient().takeMessages().size() == 1; }, waitTime / 4));
    receiver->finish();
    EXPECT_EQ(receiver->got, 1u);
    b()->invalidate();
    peer->waitForCompletion();
    other.connection->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// Only so much may wait for a side that reads too slowly, whatever has made this one send it.
TEST_F(RawEndTest, LargeAnswersThatHardlyAnybodyReads)
{
    constexpr size_t count = 3000, size = 64 * KB;
    static_assert(count * size > unsentLimitOfAll + 32 * MB);
    size_t most = 0;
    size_t answered = 0;
    bClient().setSyncMessageHandler([&](IPC::Connection&, IPC::Decoder&, UniqueRef<IPC::Encoder>& reply) {
        most = std::max(most, b()->unsentBytesForTesting());
        // One that takes nothing would end sooner.
        struct pollfd end { raw.value(), POLLIN, 0 };
        if (!(++answered % 100) && poll(&end, 1, 0) == 1)
            readSome(1);
        reply->encodeSpan(Vector<uint8_t>(FillWith { }, size, 1).span());
        b()->sendSyncReply(WTF::move(reply));
        return true;
    });
    for (uint64_t i = 1; i <= count; ++i)
        putSync(i);
    // They are here before the first answer, so that the other limit does not stop them.
    EXPECT_TRUE(sleepUntil([&] { return b()->unreceivedBytesForTesting() >= count * bytesOfMessage; }));
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    EXPECT_GT(most, unsentLimitOfAll - 1 * MB);
    EXPECT_LT(most, unsentLimitOfAll + 2 * MB);
    EXPECT_TRUE(sleepUntil([&] { return !b()->unsentBytesForTesting(); }));
}

// Then the one ends for which more than its own limit has waited for the longest time. That is neither the one that holds
// the most, nor the first that ever held so much, nor the one that was given nothing since.
TEST_F(RawEndTest, WhoReadsDoesNotEnd)
{
    static_assert((20 + 70) * MB < unsentLimitOfAll && (20 + 70 + 40) * MB > unsentLimitOfAll + 1 * MB && 20 * MB > unsentLimit);
    OtherConnection other;
    EXPECT_TRUE(sendLarge(*b(), 60 * MB));
    readAll(*b());
    EXPECT_TRUE(sendLarge(*other.connection, 20 * MB));
    EXPECT_TRUE(sendLarge(*b(), 70 * MB));
    EXPECT_TRUE(sendLarge(*other.connection, 40 * MB));
    EXPECT_TRUE(runUntil([&] { return other.client->gotDidClose(); }, waitTime / 4));
    EXPECT_EQ(other.connection->unsentBytesForTesting(), 0u);
    readAll(*b());
    EXPECT_EQ(b()->unsentBytesForTesting(), 0u);
    EXPECT_TRUE(b()->isValid());
}

// To take a little now and then does not help, and who holds little does not end for the others.
TEST_F(RawEndTest, WhoReadsALittleEnds)
{
    OtherConnection other;
    EXPECT_TRUE(sendLarge(*other.connection, 1 * MB));
    ensureConnectionWorkQueueEmpty(*other.connection);
    size_t given = 0;
    for (; given < unsentLimitOfAll + 20 * MB && b()->isValid() && other.connection->isValid(); given += 10 * MB) {
        EXPECT_TRUE(sendLarge(*b(), 10 * MB));
        ensureConnectionWorkQueueEmpty(*b());
        readSome(1);
        ensureConnectionWorkQueueEmpty(*b());
    }
    EXPECT_GT(given, unsentLimitOfAll - 10 * MB);
    EXPECT_FALSE(b()->isValid());
    EXPECT_TRUE(other.connection->isValid());
    EXPECT_GT(other.connection->unsentBytesForTesting(), 1 * MB);
}

// Many may be below their own limits, and too much waits for them together.
TEST_F(RawEndTest, LargestEndsWhenNoneIsFull)
{
    static_assert(15 * MB < unsentLimit && (8 * 13 + 15) * MB < unsentLimitOfAll && (8 * 13 + 15 + 12) * MB > unsentLimitOfAll + 1 * MB);
    std::array<OtherConnection, 9> others;
    for (size_t i = 0; i < 9; ++i)
        EXPECT_TRUE(sendLarge(*others[i].connection, (i == 4 ? 15 : 13) * MB));
    EXPECT_TRUE(sendLarge(*b(), 12 * MB));
    for (size_t i = 0; i < 9; ++i)
        EXPECT_EQ(others[i].connection->isValid(), i != 4);
    EXPECT_TRUE(b()->isValid());
}

// One message may be more than the first one that ends for it gives back.
TEST_F(RawEndTest, SeveralEndForOneLargeMessage)
{
    static_assert(17 * MB > unsentLimit && (4 * 17 + 50 + 1) * MB < unsentLimitOfAll && (2 * 17 + 100) * MB > unsentLimitOfAll && (17 + 100 + 1) * MB < unsentLimitOfAll);
    std::array<OtherConnection, 4> others;
    for (auto& other : others)
        EXPECT_TRUE(sendLarge(*other.connection, 17 * MB));
    EXPECT_TRUE(sendLarge(*b(), 50 * MB));
    for (auto& other : others)
        EXPECT_TRUE(other.connection->isValid());
    EXPECT_TRUE(sendLarge(*b(), 50 * MB));
    for (size_t i = 0; i < 4; ++i)
        EXPECT_EQ(others[i].connection->isValid(), i == 3) << i;
    EXPECT_TRUE(b()->isValid());
}

// Nobody could take what waited before the connection was opened.
TEST_F(RawEndTest, OpenedWithMuchWaiting)
{
    static_assert((20 + 40) * MB < unsentLimitOfAll && (20 + 40 + 70) * MB > unsentLimitOfAll + 1 * MB);
    auto pair = IPC::Connection::createConnectionIdentifierPair();
    UnixFileDescriptor end { pair->client.release(), UnixFileDescriptor::Adopt };
    Ref connection = IPC::Connection::createServerConnection(WTF::move(pair->server));
    EXPECT_TRUE(sendLarge(connection, 20 * MB));
    EXPECT_TRUE(sendLarge(*b(), 40 * MB));
    Ref client = MockConnectionClient::create();
    EXPECT_TRUE(connection->open(client));
    EXPECT_TRUE(sendLarge(*b(), 70 * MB));
    EXPECT_FALSE(b()->isValid());
    EXPECT_TRUE(connection->isValid());
    connection->invalidate();
}

// Several that read nothing may stay below that together, whatever waits for one that reads. When more is given to one of
// them, the one ends that holds the most.
TEST_F(RawEndTest, WhoReadsNothingForLongEnds)
{
    constexpr std::array<size_t, 4> sizes { 13, 14, 20, 13 };
    static_assert(60 * MB < unsentLimitOfIdle && (60 + 5) * MB > unsentLimitOfIdle && (60 + 30 + 5) * MB < unsentLimitOfAll);
    std::array<OtherConnection, 4> others;
    for (size_t i = 0; i < 4; ++i) {
        others[i].putGood(1);
        EXPECT_TRUE(waitForPending(*others[i].connection, 1));
        EXPECT_TRUE(sendLarge(*others[i].connection, sizes[i] * MB));
    }
    putGood(1);
    EXPECT_TRUE(runUntil([&] { return bClient().takeMessages().size() == 1; }));
    WTF::sleep(longestWait * 0.6);
    EXPECT_TRUE(sendLarge(*others[2].connection, 1 * KB)); // Does not make it look better.
    WTF::sleep(longestWait * 0.5);
    EXPECT_TRUE(sendLarge(*b(), 30 * MB));
    for (auto& other : others)
        EXPECT_TRUE(other.connection->isValid());
    EXPECT_TRUE(sendLarge(*others[0].connection, 5 * MB));
    for (size_t i = 0; i < 4; ++i)
        EXPECT_EQ(others[i].connection->isValid(), i != 2);
    readAll(*b());
    EXPECT_TRUE(b()->isValid());
}

// Nothing more has to be sent for that.
TEST_F(RawEndTest, WhoStopsReadingEnds)
{
    static_assert(70 * MB > unsentLimitOfIdle + 1 * MB);
    putGood(1);
    EXPECT_TRUE(runUntil([&] { return bClient().takeMessages().size() == 1; }));
    EXPECT_TRUE(sendLarge(*b(), 70 * MB));
    WTF::sleep(longestWait / 2);
    readSome(1 * MB);
    EXPECT_FALSE(runUntil([&] { return bClient().gotDidClose(); }, longestWait * 0.8));
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, longestWait * 2));
}

// One that has neither sent nor taken anything may still be starting. To take something is a sign too.
TEST_F(RawEndTest, StartingTakesItsTime)
{
    static_assert(70 * MB > unsentLimitOfIdle + 1 * MB && 70 * MB < unsentLimitOfAll);
    EXPECT_TRUE(sendLarge(*b(), 70 * MB));
    EXPECT_FALSE(runUntil([&] { return bClient().gotDidClose(); }, longestWait * 1.6));
    readSome(1 * MB);
    EXPECT_FALSE(runUntil([&] { return bClient().gotDidClose(); }, longestWait * 0.6));
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, longestWait * 2.5));
}

// To send something is one, and the time begins with it.
TEST_F(RawEndTest, StartingToSendIsASign)
{
    static_assert(5 * 14 * MB > unsentLimitOfIdle + 1 * MB && 4 * 15 * MB < unsentLimitOfIdle && 14 * MB < unsentLimit);
    std::array<OtherConnection, 5> others;
    auto validOnes = [&] {
        size_t count = 0;
        for (auto& other : others)
            count += other.connection->isValid();
        return count;
    };
    for (auto& other : others)
        EXPECT_TRUE(sendLarge(*other.connection, 14 * MB));
    EXPECT_FALSE(sleepUntil([&] { return validOnes() < 5; }, longestWait * 1.6));
    for (auto& other : others)
        other.putGood(1);
    EXPECT_FALSE(sleepUntil([&] { return validOnes() < 5; }, longestWait * 0.6));
    EXPECT_TRUE(sleepUntil([&] { return validOnes() == 4; }, longestWait * 2.5));
}

static size_t numberOfThreads()
{
    size_t count = 0;
    DIR* directory = opendir("/proc/self/task");
    while (readdir(directory))
        ++count;
    closedir(directory);
    return count;
}

// Neither its thread nor what that waits with. The other side may open and close them as fast as it likes.
TEST_F(RawEndTest, NothingIsLeftOfThoseThatEnded)
{
    size_t before = numberOfThreads();
    for (int i = 0; i < 20; ++i) {
        OtherConnection other;
        EXPECT_TRUE(sendLarge(*other.connection, 1 * MB));
        ensureConnectionWorkQueueEmpty(*other.connection);
    }
    EXPECT_TRUE(runUntil([&] { return numberOfThreads() <= before + 2; }, longestWait / 2));
}

// One that is closing still sends what it was given.
TEST_F(RawEndTest, ClosingOneThatNobodyReads)
{
    static_assert(70 * MB < unsentLimitOfAll && (60 + 70) * MB > unsentLimitOfAll);
    OtherConnection other;
    EXPECT_TRUE(sendLarge(*b(), 60 * MB));
    b()->invalidate();
    ensureConnectionWorkQueueEmpty(*b());
    EXPECT_GT(b()->unsentBytesForTesting(), 50 * MB);
    EXPECT_TRUE(sendLarge(*other.connection, 70 * MB));
    EXPECT_TRUE(sleepUntil([&] { return !b()->unsentBytesForTesting(); }, longestWait / 4));
    EXPECT_TRUE(other.connection->isValid());
}

// It does not when a receiver has refused a message meanwhile, and then it holds nothing any more.
TEST_F(RawEndTest, ClosingOneThatIsCutOff)
{
    Ref receiver = QueueReceiver::create(*b(), QueueReceiver::Files::No);
    BinarySemaphore isHandling, go;
    receiver->whileHandling = [&](IPC::Connection& connection) {
        isHandling.signal();
        go.wait();
        connection.markCurrentlyDispatchedMessageAsInvalid("refused"_s);
    };
    putGood(1);
    isHandling.wait();
    EXPECT_TRUE(sendLarge(*b(), 20 * MB));
    b()->invalidate();
    ensureConnectionWorkQueueEmpty(*b());
    EXPECT_GT(b()->unsentBytesForTesting(), 10 * MB);
    go.signal();
    EXPECT_TRUE(sleepUntil([&] { return !b()->unsentBytesForTesting(); }, longestWait / 4));
    receiver->finish();
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// What it holds of the other direction is no reason for that.
TEST_F(RawEndTest, ClosingOneThatHoldsTheMost)
{
    static_assert(110 * MB < unreceivedLimitOfAll && (110 + 20) * MB > unreceivedLimitOfAll + 1 * MB);
    OtherConnection larger;
    Ref receiver = QueueReceiver::create(*larger.connection, QueueReceiver::Files::No);
    BinarySemaphore isHandling, go;
    receiver->whileHandling = [&](IPC::Connection&) {
        isHandling.signal();
        go.wait();
    };
    EXPECT_TRUE(larger.putLarge(1, 110 * MB));
    isHandling.wait();
    EXPECT_TRUE(sendLarge(*larger.connection, 4 * MB));
    larger.connection->invalidate();
    Ref peer = Thread::create("peer"_s, [&] { readRequestAndReply([&] { putLarge(1, 20 * MB); }); });
    EXPECT_TRUE(b()->sendSync(SyncTestMessage { }, 1, waitTime).succeeded());
    peer->waitForCompletion();
    ensureConnectionWorkQueueEmpty(*larger.connection);
    EXPECT_GE(larger.connection->unsentBytesForTesting(), 4 * MB);
    go.signal();
    receiver->finish();
    larger.connection->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// Nor is a file of a message that came before, for which a thread here finds no room. That may be while the connection
// is closing, or while this thread is still at the invalidation and tells those who wait for a reply.
class RawEndClosingTest : public RawEndTest, public testing::WithParamInterface<bool> { };
TEST_P(RawEndClosingTest, FindsNoRoom)
{
    Ref receiver = QueueReceiver::create(*b());
    g_claimsToRefuse = always;
    putFile(1);
    EXPECT_TRUE(sleepUntil([&] { return g_claimsToRefuse < always; }));
    if (GetParam()) {
        b()->sendWithAsyncReply(AsyncTestMessage { }, [&](uint64_t) { receiver->finish(); }, 1);
        readAsyncRequest();
    }
    EXPECT_TRUE(sendLarge(*b(), 4 * MB));
    b()->invalidate();
    receiver->finish();
    EXPECT_EQ(receiver->got, 0u);
    ensureConnectionWorkQueueEmpty(*b());
    EXPECT_GE(b()->unsentBytesForTesting(), 4 * MB);
    std::array<uint8_t, 4096> bytes;
    size_t got = 0;
    for (ssize_t count; (count = read(raw.value(), bytes.data(), bytes.size())) > static_cast<ssize_t>(sizeof(Header)); )
        got += count;
    EXPECT_GT(got, 4 * MB);
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}
INSTANTIATE_TEST_SUITE_P(WhileInvalidating, RawEndClosingTest, testing::Bool());

// One like that still counts, and ends when it is too much.
TEST_F(RawEndTest, ClosingOneThatFoundNoRoom)
{
    static_assert(70 * MB < unsentLimitOfAll && (60 + 70) * MB > unsentLimitOfAll);
    OtherConnection other;
    Ref receiver = QueueReceiver::create(*b());
    g_claimsToRefuse = always;
    putFile(1);
    EXPECT_TRUE(sleepUntil([&] { return g_claimsToRefuse < always; }));
    EXPECT_TRUE(sendLarge(*b(), 60 * MB));
    b()->invalidate();
    receiver->finish();
    ensureConnectionWorkQueueEmpty(*b());
    EXPECT_GE(b()->unsentBytesForTesting(), 60 * MB);
    EXPECT_TRUE(sendLarge(*other.connection, 70 * MB));
    EXPECT_TRUE(sleepUntil([&] { return !b()->unsentBytesForTesting(); }, longestWait / 8));
    EXPECT_TRUE(other.connection->isValid());
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// The dispatcher finds that a file is gone when its connection has ended by itself. The files that were sent before are
// the other side's for some time more.
TEST_F(RawEndTest, ClosingOneWhoseDispatcherLosesAFile)
{
    putFile(1);
    EXPECT_TRUE(waitForPending(*b(), 1));
    sendFile(*b(), 1);
    EXPECT_EQ(b()->flushSentMessages(waitTime), IPC::Error::NoError);
    auto reply = makeUniqueRef<IPC::Encoder>(IPC::MessageName::SyncMessageReply, 1);
    for (size_t i = 0; i < 255; ++i)
        reply->addAttachment({ });
    b()->sendSyncReply(WTF::move(reply));
    EXPECT_TRUE(sleepUntil([&] { return !b()->isValid(); }));
    ensureConnectionWorkQueueEmpty(*b());
    g_refusedClaimError = ENOENT;
    g_claimsToRefuse = 1;
    EXPECT_TRUE(runUntil([&] { return !g_claimsToRefuse; }));
    ensureConnectionWorkQueueEmpty(*b());
    EXPECT_FALSE(isClosedWithin(20_ms));
    std::array<uint8_t, 4096> bytes;
    ASSERT_GT(read(raw.value(), bytes.data(), bytes.size()), static_cast<ssize_t>(sizeof(Header)));
    Header header;
    memcpySpan(asMutableByteSpan(header), std::span<const uint8_t> { bytes }.first(sizeof(Header)));
    Hypha::ClaimedFile file { Hypha::KindWaterhole, 9, 1 << 20, 0, 0 };
    EXPECT_EQ(Hypha::claim(raw.value(), header.offerNumber, &file, 1), 0);
    close(file.fileDescriptor);
    EXPECT_TRUE(bClient().takeMessages().isEmpty());
}

// Two threads find at the same time that too much waits.
TEST_F(RawEndTest, TwoThreadsPassTheLimit)
{
    std::array<OtherConnection, 4> others;
    auto sum = [&] {
        size_t bytes = 0;
        for (auto& other : others)
            bytes += other.connection->unsentBytesForTesting();
        return bytes;
    };
    std::array<RefPtr<Thread>, 2> threads;
    for (size_t t = 0; t < 2; ++t) {
        threads[t] = Thread::create("sender"_s, [&, t] {
            for (size_t i = 0; i < 10; ++i)
                sendLarge(*others[t * 2 + i % 2].connection, 20 * MB);
        });
    }
    for (auto& thread : threads)
        thread->waitForCompletion();
    EXPECT_TRUE(sleepUntil([&] { return sum() <= unsentLimitOfAll; }, longestWait / 4));
    EXPECT_TRUE(std::ranges::any_of(others, [](auto& other) { return other.connection->isValid(); }));
    EXPECT_FALSE(std::ranges::all_of(others, [](auto& other) { return other.connection->isValid(); }));
}

// What waits may be files, and each is a descriptor of this process.
TEST_F(RawEndTest, FilesThatNobodyReads)
{
    constexpr size_t most = unsentLimitOfAll / bytesOfFile;
    while (b()->flushSentMessages(50_ms) == IPC::Error::NoError)
        EXPECT_TRUE(sendLarge(*b(), 4 * KB));
    size_t before = openDescriptors();
    size_t count = 0;
    while (count < most * 2 && trySendFile(*b(), 1))
        ++count;
    // Each message takes a page beside its file, and a little more.
    EXPECT_GE(count, most - most / 32);
    EXPECT_LE(count, most);
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    EXPECT_TRUE(sleepUntil([&] { return openDescriptors() <= before; }, waitTime / 4));
}

// Several connections hold no more together than one, however few each has.
TEST_F(RawEndTest, FewFilesForEachOfSeveral)
{
    static_assert(126 * MB < unsentLimitOfAll && 126 * MB + 4 * 3 * bytesOfFile > unsentLimitOfAll && 4 * bytesOfFile <= 1 * MB);
    OtherConnection others[4];
    for (auto& other : others) {
        while (other.connection->flushSentMessages(50_ms) == IPC::Error::NoError)
            EXPECT_TRUE(sendLarge(*other.connection, 4 * KB));
    }
    EXPECT_TRUE(sendLarge(*b(), 126 * MB));
    EXPECT_TRUE(b()->isValid());
    for (auto& other : others) {
        for (int i = 0; i < 3; ++i)
            EXPECT_TRUE(trySendFile(*other.connection, 1));
    }
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, longestWait / 4));
    for (auto& other : others)
        EXPECT_TRUE(other.connection->isValid());
}

// Large ones may wait for many at once, and this side holds them once. But not for ever.
TEST_F(RawEndTest, LargeFilesThatNobodyReads)
{
    static_assert(3 * 45 * MB > unsentLimitOfAll);
    putGood(1);
    while (b()->flushSentMessages(50_ms) == IPC::Error::NoError)
        EXPECT_TRUE(sendLarge(*b(), 4 * KB));
    for (int i = 0; i < 3; ++i)
        EXPECT_TRUE(trySendFile(*b(), 1, 45 * MB));
    EXPECT_FALSE(runUntil([&] { return bClient().gotDidClose(); }, longestWait / 2));
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, longestWait * 2));
}

// Small ones take a page beside the message itself.
TEST_F(RawEndTest, SmallAnswersCountWhatTheyTake)
{
    constexpr size_t count = 100;
    HeldQueue queue { *b() };
    for (size_t i = 0; i < count; ++i)
        EXPECT_TRUE(sendLarge(*b(), 600));
    EXPECT_GT(b()->unsentBytesForTesting(), count * (4096 + 512));
    EXPECT_LT(b()->unsentBytesForTesting(), count * (4096 + 1024));
    queue.go();
}

// The other side has no part in what waits for a connection to be opened.
TEST_F(RawEndTest, NotOpenedYetDoesNotCount)
{
    static_assert(13 * 10 * MB > unsentLimitOfAll);
    auto pair = IPC::Connection::createConnectionIdentifierPair();
    UnixFileDescriptor end { pair->client.release(), UnixFileDescriptor::Adopt };
    Ref connection = IPC::Connection::createServerConnection(WTF::move(pair->server));
    for (int i = 0; i < 13; ++i)
        EXPECT_TRUE(sendLarge(connection, 10 * MB));
    EXPECT_TRUE(sendLarge(*b(), 2 * MB));
    EXPECT_TRUE(connection->isValid());
    EXPECT_TRUE(b()->isValid());
    connection->invalidate();
}

// So does a receiver with a queue of its own.
TEST_F(RawEndTest, ReceiverOnAQueueRefuses)
{
    Ref receiver = QueueReceiver::create(*b(), QueueReceiver::Files::No);
    receiver->whileHandling = [](IPC::Connection& connection) {
        connection.markCurrentlyDispatchedMessageAsInvalid("refused"_s);
    };
    putGood(1);
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 1u);
    EXPECT_TRUE(isClosedWithin(1_s));
    receiver->finish();
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// And one of a message that its thread has waited for by name.
TEST_F(RawEndTest, WaitedForAndRefused)
{
    bClient().setAsyncMessageHandler([&](IPC::Connection& connection, IPC::Decoder&) {
        connection.markCurrentlyDispatchedMessageAsInvalid("refused"_s);
        return true;
    });
    putGood(1);
    EXPECT_EQ(b()->waitForAndDispatchImmediately<MockTestMessage1>(1, waitTime), IPC::Error::NoError);
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 1u);
    EXPECT_TRUE(isClosedWithin(1_s));
}

// A receiver may have the thread of the connection's other messages, and its handler may run the loop that brings
// one of those. Each is refused by itself.
TEST_F(RawEndTest, RefusedInsideAReceiversMessage)
{
    Ref receiver = MockConnectionClient::create();
    bool isInnerThere = false, isOuterThrough = false;
    receiver->setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder&) {
        isOuterThrough = runUntil([&] { return isInnerThere; }, waitTime / 4);
        return true;
    });
    bClient().setAsyncMessageHandler([&](IPC::Connection& connection, IPC::Decoder&) {
        connection.markCurrentlyDispatchedMessageAsInvalid("refused"_s);
        return isInnerThere = true;
    });
    b()->addMessageReceiver(RunLoop::mainSingleton(), receiver.get(), IPC::ReceiverName::IPCTester);
    putGood(1);
    putGood(2, IPC::MessageName::IPCStreamTester_EmptyMessage);
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 2));
    EXPECT_TRUE(isOuterThrough);
    EXPECT_EQ(bClient().takeInvalidMessages(), (Vector<IPC::MessageName> { IPC::MessageName::IPCStreamTester_EmptyMessage }));
    b()->removeMessageReceiver(IPC::ReceiverName::IPCTester);
}

TEST_F(RawEndTest, RefusedAfterOneInside)
{
    Ref receiver = MockConnectionClient::create();
    size_t got = 0;
    receiver->setAsyncMessageHandler([&](IPC::Connection& connection, IPC::Decoder&) {
        if (++got == 1) {
            EXPECT_TRUE(runUntil([&] { return got == 2; }, waitTime / 4));
            connection.markCurrentlyDispatchedMessageAsInvalid("refused"_s);
        }
        return true;
    });
    b()->addMessageReceiver(RunLoop::mainSingleton(), receiver.get(), IPC::ReceiverName::IPCTester);
    putGood(1);
    putGood(2);
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }, waitTime / 4));
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 1u);
    b()->removeMessageReceiver(IPC::ReceiverName::IPCTester);
}

// The connections of a thread share what is received before a reply. One of them ends, and the last of
// those messages was its own.
TEST_F(RawEndTest, ReplyAfterAnotherConnectionEnded)
{
    OtherConnection other;
    BinarySemaphore isSent;
    size_t got = 0;
    bClient().setSyncMessageHandler([&](IPC::Connection&, IPC::Decoder&, UniqueRef<IPC::Encoder>&) {
        if (++got == 1) {
            isSent.wait();
            ensureConnectionWorkQueueEmpty(*b());
            WTF::sleep(50_ms);
            other.connection->invalidate();
        }
        return true;
    });
    Ref peer = Thread::create("peer"_s, [&] {
        readRequestAndReply([&] {
            putSync(1);
            WTF::sleep(50_ms);
            putSync(2);
            WTF::sleep(50_ms);
            other.putSync(3);
            WTF::sleep(50_ms);
        });
        isSent.signal();
    });
    EXPECT_TRUE(b()->sendSync(SyncTestMessage { }, 1, waitTime).succeeded());
    EXPECT_EQ(got, 2u);
    peer->waitForCompletion();
}

// This side ends the connection. The other side learns of it at once, whoever still has a message here.
TEST_F(RawEndTest, EndIsSeenWhileAnotherThreadIsBusy)
{
    Ref receiver = QueueReceiver::create(*b());
    receiver->hold();
    putFile(1);
    EXPECT_TRUE(sleepUntil([&] { return waitingFiles() == 1; }));
    ensureConnectionWorkQueueEmpty(*b());
    put({ First, 0, 0, 0 }); // Not a message.
    EXPECT_TRUE(isClosedWithin(1_s));
    receiver->go();
    receiver->finish();
    EXPECT_EQ(receiver->got, 0u);
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// This side has no memory to read with, for so long that it gives up.
TEST_F(RawEndTest, EndIsSeenAfterAReadThatFailed)
{
    Ref receiver = QueueReceiver::create(*b());
    receiver->hold();
    putFile(1);
    WTF::sleep(50_ms);
    ensureConnectionWorkQueueEmpty(*b());
    EXPECT_EQ(waitingFiles(), 1u);
    g_readsToRefuse = always;
    putGood(2);
    EXPECT_TRUE(isClosedWithin(longestWait * 2));
    receiver->go();
    receiver->finish();
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// Nor does it matter that its queue is full, so that it could not be told.
TEST_F(RawEndTest, ClosingEndsBehindAFullQueue)
{
    Ref receiver = QueueReceiver::create(*b());
    receiver->hold();
    putFile(1);
    EXPECT_TRUE(sleepUntil([&] { return waitingFiles() == 1; }));
    ensureConnectionWorkQueueEmpty(*b());
    // As many as the queue takes, and then one that cannot be sent.
    size_t count = 0;
    for (OtherConnection other; ; ++count) {
        other.connection->send(MockTestMessage1 { }, 1);
        if (other.connection->flushSentMessages(200_ms) != IPC::Error::NoError)
            break;
    }
    for (size_t i = 0; i < count; ++i)
        b()->send(MockTestMessage1 { }, 1);
    EXPECT_EQ(b()->flushSentMessages(waitTime), IPC::Error::NoError);
    auto reply = makeUniqueRef<IPC::Encoder>(IPC::MessageName::SyncMessageReply, 1);
    for (size_t i = 0; i < 255; ++i)
        reply->addAttachment({ });
    b()->sendSyncReply(WTF::move(reply));
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_FALSE(isClosedWithin(longestWait / 4));
    EXPECT_TRUE(isClosedWithin(longestWait * 1.5));
    receiver->go();
    receiver->finish();
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// A stream has a mark for every message that goes beside it, so there none may be missing.
TEST_F(HyphaConnectionTest, MessageThatIsTooLargeForAStream)
{
    auto stream = IPC::StreamClientConnection::create(12, 1_s);
    ASSERT_TRUE(stream);
    Ref client = MockConnectionClient::create();
    stream->streamConnection->open(client);
    stream->streamConnection->send(StreamTestMessage { { [](auto& encoder) {
        for (size_t i = 0; i < 255; ++i)
            encoder.addAttachment({ });
    } } }, ObjectIdentifier<StreamTestMessage> { 1 });
    EXPECT_TRUE(runUntil([&] { return client->gotDidClose(); }));
    stream->streamConnection->invalidate();
}

struct StreamSyncMessageForAFile {
    static constexpr bool isSync = true, isStreamEncodable = true, isReplyStreamEncodable = false;
    static constexpr IPC::MessageName name() { return IPC::MessageName::IPCStreamTester_SyncMessageNotStreamEncodableReply; }
    using ReplyArguments = std::tuple<MaybeFile>;
    template<typename Encoder> void encode(Encoder&) { }
};

struct StreamMessageInTheBuffer {
    static constexpr bool isSync = false, isStreamEncodable = true, isStreamBatched = false;
    static constexpr IPC::MessageName name() { return IPC::MessageName::IPCStreamTester_AsyncPing; }
    template<typename Encoder> void encode(Encoder&) { }
};

// Receives what a stream brings, and answers with a file.
class StreamReceiver final : public IPC::StreamServerConnection::Client {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(StreamReceiver);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(StreamReceiver);
public:
    static Ref<StreamReceiver> create() { return adoptRef(*new StreamReceiver); }
    void didReceiveStreamMessage(IPC::StreamServerConnection& connection, IPC::Decoder& decoder) final
    {
        if (decoder.isSyncMessage()) {
            auto memory = WebCore::SharedMemory::allocate(64);
            memory->mutableSpan()[0] = RawEnd::valueOfFile;
            connection.sendSyncReply<StreamSyncMessageForAFile>(decoder.syncRequestID(), MaybeFile { memory->createHandle(WebCore::SharedMemory::Protection::ReadOnly) });
        } else if (decoder.messageName() == StreamTestMessage::name())
            files += HyphaConnectionTest::hasItsFile(decoder);
        ++got;
    }
    void didReceiveInvalidMessage(IPC::StreamServerConnection&, IPC::MessageName, const Vector<uint32_t>&) final { ++invalid; }
    std::atomic<unsigned> got { 0 }, files { 0 }, invalid { 0 };
private:
    StreamReceiver() = default;
};

// Messages with files go beside the stream, and so do their replies.
class StreamFileTest : public HyphaConnectionTest {
public:
    void SetUp() override
    {
        HyphaConnectionTest::SetUp();
        auto pair = IPC::StreamClientConnection::create(12, waitTime);
        ASSERT_TRUE(pair);
        stream = WTF::move(pair->streamConnection);
        server = IPC::StreamServerConnection::tryCreate(WTF::move(pair->connectionHandle), { });
        stream->setSemaphores(copyViaEncoder(queue->wakeUpSemaphore()).value(), copyViaEncoder(server->clientWaitSemaphore()).value());
        stream->open(client);
        onQueue([&] {
            server->open(receiver, queue);
            server->startReceivingMessages(receiver, IPC::receiverName(StreamTestMessage::name()), 1);
        });
    }
    void TearDown() override
    {
        refuseNothing();
        stream->invalidate();
        onQueue([&] {
            server->stopReceivingMessages(IPC::receiverName(StreamTestMessage::name()), 1);
            server->invalidate();
        });
        queue->stopAndWaitForCompletion();
        HyphaConnectionTest::TearDown();
    }
    void onQueue(NOESCAPE const Function<void()>& function)
    {
        BinarySemaphore isDone;
        queue->dispatch([&] {
            function();
            isDone.signal();
        });
        isDone.wait();
    }
    void sendFileBeside(uint64_t receiverID = 1)
    {
        stream->send(StreamTestMessage { { [](auto& encoder) {
            auto memory = WebCore::SharedMemory::allocate(64);
            memory->mutableSpan()[0] = 1;
            encoder << *memory->createHandle(WebCore::SharedMemory::Protection::ReadOnly);
        } } }, ObjectIdentifier<StreamTestMessage> { receiverID });
    }
    const ObjectIdentifier<StreamTestMessage> destination { 1 };
    const Ref<IPC::StreamConnectionWorkQueue> queue { IPC::StreamConnectionWorkQueue::create("StreamFileTest"_s) };
    const Ref<StreamReceiver> receiver { StreamReceiver::create() };
    const Ref<MockConnectionClient> client { MockConnectionClient::create() };
    RefPtr<IPC::StreamClientConnection> stream;
    RefPtr<IPC::StreamServerConnection> server;
};

TEST_F(StreamFileTest, FilesArrive)
{
    sendFileBeside();
    EXPECT_TRUE(RawEnd::isFileOfAReply(std::get<0>(stream->sendSync(StreamSyncMessageForAFile { }, destination).takeReply())));
    EXPECT_EQ(receiver->got, 2u);
    EXPECT_EQ(receiver->files, 1u);
}

// The other side may have ended. Nobody calls its message invalid, and nothing behind that is received, also when the
// message after it has no receiver and is skipped.
TEST_F(StreamFileTest, MessageWhoseFileIsGone)
{
    BinarySemaphore isHeld, go;
    queue->dispatch([&] {
        isHeld.signal();
        go.wait();
    });
    isHeld.wait();
    // Its side takes files as they come, unless there is no room.
    g_claimsToRefuse = 2;
    sendFileBeside();
    stream->send(StreamMessageInTheBuffer { }, destination);
    sendFileBeside(2);
    EXPECT_TRUE(sleepUntil([&] { return !g_claimsToRefuse; }));
    ensureConnectionWorkQueueEmpty(server->connection());
    g_refusedClaimError = ENOENT;
    g_claimsToRefuse = 1;
    go.signal();
    EXPECT_TRUE(runUntil([&] { return client->gotDidClose(); }));
    // Each of these looks at the streams once more.
    for (int i = 0; i < 4; ++i)
        onQueue([] { });
    EXPECT_EQ(receiver->got, 0u);
    EXPECT_EQ(receiver->invalid, 0u);
}

// What the test above has, without the loss.
TEST_F(StreamFileTest, MessageWithoutAReceiverIsSkipped)
{
    stream->send(StreamMessageInTheBuffer { }, destination);
    sendFileBeside(2);
    EXPECT_TRUE(RawEnd::isFileOfAReply(std::get<0>(stream->sendSync(StreamSyncMessageForAFile { }, destination).takeReply())));
    EXPECT_EQ(receiver->got, 2u);
    EXPECT_EQ(receiver->invalid, 0u);
}

TEST_F(StreamFileTest, ReplyWhoseFileIsGone)
{
    g_refusedClaimError = ENOENT;
    g_claimsToRefuse = 1;
    EXPECT_EQ(stream->sendSync(StreamSyncMessageForAFile { }, destination).error(), IPC::Error::InvalidConnection);
    EXPECT_TRUE(runUntil([&] { return client->gotDidClose(); }));
    EXPECT_EQ(client->takeInvalidMessages().size(), 0u);
}

// The thread that would receive the message goes on with its other work.
TEST_F(RawEndTest, RoomIsNotWaitedForAsleep)
{
    uint64_t got = 0;
    bool good = true;
    takeRawFiles(got, good);
    OtherConnection other;
    g_claimsToRefuse = always;
    putFile(1);
    putFile(2);
    EXPECT_TRUE(waitForPending(*b(), 2));
    Seconds longest;
    for (auto end = MonotonicTime::now() + 500_ms; MonotonicTime::now() < end; ) {
        auto start = MonotonicTime::now();
        RunLoop::cycle();
        longest = std::max(longest, MonotonicTime::now() - start);
        WTF::sleep(1_ms);
    }
    EXPECT_LT(longest, 200_ms);
    other.putGood(1);
    EXPECT_TRUE(runUntil([&] { return other.client->takeMessages().size() == 1; }, 500_ms));
    EXPECT_EQ(got, 0u);
    g_claimsToRefuse = 0;
    EXPECT_TRUE(runUntil([&] { return got == 2; }));
    EXPECT_TRUE(good);
}

// The end of a connection does not overtake its messages either.
TEST_F(RawEndTest, EndComesAfterMessagesThatWaitForRoom)
{
    uint64_t got = 0;
    bool good = true;
    takeRawFiles(got, good);
    g_claimsToRefuse = 20;
    putFile(1);
    putFile(2);
    put({ Closing, 0, 0, 0 });
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_EQ(g_claimsToRefuse, 0);
    EXPECT_EQ(got, 2u);
    EXPECT_TRUE(good);
}

// A thread that has nothing else to do waits asleep, but not for long. After a message that is lost
// nobody receives any.
TEST_F(RawEndTest, AnotherThreadWaitsForRoom)
{
    // It would wait for longer while another thread were handling files. This one is through with them.
    OtherConnection other;
    Ref otherReceiver = QueueReceiver::create(*other.connection);
    other.putFile(1);
    EXPECT_TRUE(sleepUntil([&] { return otherReceiver->got == 1; }));
    otherReceiver->finish();
    other.connection->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
    Ref receiver = QueueReceiver::create(*b());
    g_claimsToRefuse = 7;
    for (uint64_t i = 1; i <= 3; ++i)
        putFile(i);
    EXPECT_TRUE(sleepUntil([&] { return receiver->got == 3; }));
    EXPECT_TRUE(receiver->isGood);
    receiver->hold();
    g_claimsToRefuse = always;
    putFile(4);
    putGood(5);
    EXPECT_TRUE(sleepUntil([&] { return waitingFiles() == 1; }));
    WTF::sleep(50_ms);
    auto start = MonotonicTime::now();
    receiver->go();
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_GT(MonotonicTime::now() - start, 900_ms);
    EXPECT_LT(MonotonicTime::now() - start, longestWait);
    receiver->finish();
    EXPECT_EQ(receiver->got, 3u);
    b()->removeWorkQueueMessageReceiver(IPC::ReceiverName::IPCTester);
}

// A peer that dies takes its files with it. Nothing after the message that had them is received, and
// nobody calls it invalid.
TEST_F(RawEndTest, SenderIsGoneBeforeItsFilesAreReceived)
{
    putGood(1);
    putFile(2);
    putGood(3);
    EXPECT_TRUE(waitForPending(*b(), 3));
    {
        // Its own thread would take the last message out, so this thread finds it there.
        HeldQueue queue { *b() };
        raw = { };
        EXPECT_TRUE(runUntil([&] { return !b()->pendingMessageCountForTesting(); }));
        queue.go();
    }
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_EQ(bClient().takeMessages().size(), 1u);
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 0u);
}

// The same when the thread that waited for the message takes the files itself, and the sender only took
// them back.
TEST_F(RawEndTest, OfferIsGoneBeforeAWaitingThreadTakesItsFiles)
{
    bool isHandled = false;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder&) { return isHandled = true; });
    putFile(1);
    putGood(2);
    EXPECT_TRUE(waitForPending(*b(), 2));
    EXPECT_EQ(Hypha::dropOffer(raw.value(), lastOffer), 0);
    EXPECT_EQ(b()->waitForAndDispatchImmediately<MockTestMessage1>(1, waitTime), IPC::Error::InvalidConnection);
    EXPECT_FALSE(b()->isValid());
    EXPECT_TRUE(runUntil([&] { return bClient().gotDidClose(); }));
    EXPECT_FALSE(isHandled);
    EXPECT_EQ(bClient().takeInvalidMessages().size(), 0u);
}

// Or for a reply. Who asked then hears that there is none.
TEST_F(RawEndTest, WaitsForAReplyWhoseFileIsLost)
{
    bool isHandled = false, hasFile = false;
    auto request = b()->sendWithAsyncReply(AsyncTestMessageForAFile { }, [&](MaybeFile&& file) {
        isHandled = true;
        hasFile = !!file;
    }, 1);
    EXPECT_EQ(readAsyncRequest(), request->toUInt64());
    putFileReply(request->toUInt64(), AsyncTestMessage::asyncMessageReplyName(), Offer::IsGone);
    EXPECT_EQ(b()->waitForAsyncReplyAndDispatchImmediately<AsyncTestMessageForAFile>(*request, waitTime), IPC::Error::InvalidConnection);
    EXPECT_FALSE(isHandled);
    EXPECT_TRUE(runUntil([&] { return isHandled; }));
    EXPECT_FALSE(hasFile);
}

TEST_F(RawEndTest, ClaimThatNeverFindsRoom)
{
    g_claimsToRefuse = always;
    auto start = MonotonicTime::now();
    putGood(1);
    putFile(2);
    putGood(3);
    expectEnd();
    EXPECT_GT(MonotonicTime::now() - start, longestWait * 0.9);
    // A pause between two attempts, of 4 ms.
    EXPECT_GT(g_claimsToRefuse, always - 700);
    g_claimsToRefuse = 0;
}

// A read that finds no memory has taken nothing.
TEST_F(RawEndTest, ReadWaitsForMemory)
{
    g_readsToRefuse = 7;
    putGood(1);
    putGood(2);
    size_t got = 0;
    EXPECT_TRUE(runUntil([&] { return (got += bClient().takeMessages().size()) == 2; }));
    EXPECT_EQ(g_readsToRefuse, 0);
}

TEST_F(RawEndTest, ReadThatNeverFindsMemory)
{
    putGood(1);
    EXPECT_TRUE(waitForPending(*b(), 1));
    g_readsToRefuse = always;
    auto start = MonotonicTime::now();
    putGood(2);
    expectEnd();
    EXPECT_GT(MonotonicTime::now() - start, longestWait * 0.9);
    // A pause between two attempts, up to 16 ms.
    EXPECT_GT(g_readsToRefuse, always - 400);
}

// Two times without memory are no long time without it, whatever lies between them. The first meets a read
// that would have found nothing, and nobody writes when it is over.
TEST_F(RawEndTest, ShortagesFarApart)
{
    g_emptyReadsToRefuse = always;
    putGood(1);
    EXPECT_TRUE(waitForPending(*b(), 1));
    WTF::sleep(longestWait * 0.6);
    g_emptyReadsToRefuse = 0;
    WTF::sleep(100_ms);
    g_readsToRefuse = always;
    putGood(2);
    WTF::sleep(longestWait * 0.6);
    g_readsToRefuse = 0;
    EXPECT_TRUE(waitForPending(*b(), 2));
}

// The same when the read between them found a message, and another was there at once.
TEST_F(RawEndTest, ShortageAfterEachMessage)
{
    HeldQueue queue { *b() };
    putGood(1);
    putGood(2);
    g_readsToRefuse = always;
    queue.go();
    WTF::sleep(longestWait * 0.6);
    g_readsBeforeRefusal = 1;
    EXPECT_TRUE(waitForPending(*b(), 1));
    WTF::sleep(longestWait * 0.6);
    EXPECT_EQ(b()->pendingMessageCountForTesting(), 1u);
    g_readsToRefuse = 0;
    EXPECT_TRUE(waitForPending(*b(), 2));
}

// When this thread no longer waits, its connections read no further than before.
TEST_F(RawEndTest, NobodyWaitsAnyMore)
{
    for (uint64_t i = 1; i <= 16; ++i)
        EXPECT_TRUE(putLarge(i, 1 << 20));
    EXPECT_TRUE(waitForPending(*b(), 16));
    putGood(17);
    g_readsToRefuse = always;
    EXPECT_EQ(b()->waitForAndDispatchImmediately<MockTestMessage1>(500, 200_ms), IPC::Error::Timeout);
    EXPECT_LT(g_readsToRefuse, always);
    WTF::sleep(50_ms);
    g_readsToRefuse = 1;
    WTF::sleep(200_ms);
    EXPECT_EQ(g_readsToRefuse, 1);
    size_t got = 0;
    bClient().setAsyncMessageHandler([&](IPC::Connection&, IPC::Decoder&) { return !!++got; });
    EXPECT_TRUE(runUntil([&] { return got == 17; }));
    EXPECT_FALSE(bClient().gotDidClose());
}

// The other side is gone. Not all that it sent is read, because those who would receive it wait here.
TEST_F(RawEndTest, WaitEndsWithTheOtherSide)
{
    Ref peer = Thread::create("peer"_s, [&] {
        for (uint64_t i = 1; i <= 40; ++i)
            putLarge(i, 1 << 20);
        raw = { };
    });
    EXPECT_NE(b()->waitForAndDispatchImmediately<MockTestMessage1>(500, 5_s), IPC::Error::Timeout);
    peer->waitForCompletion();
}

TEST_F(RawEndTest, FlushEndsWithTheOtherSide)
{
    for (uint64_t i = 1; i <= 16; ++i)
        EXPECT_TRUE(putLarge(i, 1 << 20));
    EXPECT_TRUE(waitForPending(*b(), 16));
    // It learns of the end by reading, and that much later than by sending.
    g_readsToRefuse = 20;
    raw = { };
    b()->send(MockTestMessage1 { }, 1); // It alone: any other would still be in the queue.
    auto result = b()->flushSentMessages(3_s);
    EXPECT_EQ(g_readsToRefuse, 0);
    EXPECT_NE(result, IPC::Error::Timeout);
    EXPECT_NE(result, IPC::Error::NoError);
}

TEST_F(RawEndTest, InvalidateWhileAClaimWaits)
{
    size_t before = openDescriptors();
    g_claimsToRefuse = always;
    sendFile(*b(), 1);
    putFile(1);
    putGood(2);
    EXPECT_TRUE(runUntil([&] { return g_claimsToRefuse < always - 3; }));
    b()->invalidate();
    EXPECT_FALSE(runUntil([] { return false; }, 100_ms));
    EXPECT_FALSE(isClosedWithin(0_s)); // it has offered a file
    raw = { };
    EXPECT_TRUE(runUntil([&] { return openDescriptors() <= before - 2; }, longestWait / 2));
    EXPECT_EQ(bClient().takeMessages().size(), 0u);
}

// Another holder of the connection's own end, as a sender that kept what it gave away.
TEST_F(RawEndTest, InvalidateWhileAnotherHoldsTheEnd)
{
    auto pair = IPC::Connection::createConnectionIdentifierPair();
    UnixFileDescriptor other { pair->client.release(), UnixFileDescriptor::Adopt };
    int fd = pair->server.handle.release();
    UnixFileDescriptor kept { fd, UnixFileDescriptor::Duplicate };
    Ref connection = IPC::Connection::createServerConnection(IPC::Connection::Identifier { UnixFileDescriptor { fd, UnixFileDescriptor::Adopt } });
    auto client = MockConnectionClient::create();
    ASSERT_TRUE(connection->open(client));
    // After a message it looks for the next one, and there is none.
    auto message = goodMessage(1);
    ASSERT_EQ(write(other.value(), message.span().data(), message.size()), static_cast<ssize_t>(message.size()));
    WTF::sleep(10_ms);
    auto start = MonotonicTime::now();
    connection->invalidate();
    ensureConnectionWorkQueueEmpty(connection);
    EXPECT_LT(MonotonicTime::now() - start, 1_s);
    EXPECT_FALSE(client->gotDidClose());
}

// No descriptors are left for the pipe that wakes its run loop.
TEST_F(RawEndTest, OpensWithRoomForItsLoopAlone)
{
    auto pair = IPC::Connection::createConnectionIdentifierPair();
    UnixFileDescriptor other { pair->client.release(), UnixFileDescriptor::Adopt };
    Ref connection = IPC::Connection::createServerConnection(WTF::move(pair->server));
    auto client = MockConnectionClient::create();
    struct rlimit usual;
    ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &usual), 0);
    int next = dup(other.value());
    close(next);
    struct rlimit none { static_cast<rlim_t>(next), usual.rlim_max };
    ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &none), 0);
    bool isOpen = connection->open(client);
    ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &usual), 0);
    EXPECT_FALSE(isOpen);
    // Not every caller looks at that answer.
    EXPECT_EQ(connection->waitForAndDispatchImmediately<MockTestMessage1>(1, 1_s), IPC::Error::InvalidConnection);
    EXPECT_EQ(connection->send(MockTestMessage1 { }, 1), IPC::Error::InvalidConnection);
    connection->invalidate();
}

TEST_F(RawEndTest, OpensOnAHyphaAlone)
{
    auto memory = WebCore::SharedMemory::allocate(64);
    auto handle = memory->createHandle(WebCore::SharedMemory::Protection::ReadWrite);
    Ref connection = IPC::Connection::createServerConnection(IPC::Connection::Identifier { handle->releaseHandle() });
    auto client = MockConnectionClient::create();
    EXPECT_FALSE(connection->open(client));
    connection->invalidate();
}

TEST(HyphaSemaphore, CountsAndTimesOut)
{
    IPC::Semaphore semaphore;
    EXPECT_FALSE(semaphore.waitFor(0_s));
    semaphore.signal();
    semaphore.signal();
    EXPECT_TRUE(semaphore.wait());
    EXPECT_TRUE(semaphore.waitFor(0_s));
    auto start = MonotonicTime::now();
    EXPECT_FALSE(semaphore.waitFor(30_ms));
    EXPECT_GE(MonotonicTime::now() - start, 25_ms);
}

TEST(HyphaSemaphore, BothSides)
{
    IPC::Semaphore made;
    IPC::Semaphore given { made.duplicateDescriptor() };
    IPC::Semaphore givenToo { made.duplicateDescriptor() };
    given.signal();
    givenToo.signal();
    EXPECT_TRUE(made.waitFor(1_s));
    EXPECT_TRUE(made.waitFor(1_s));
    EXPECT_FALSE(made.waitFor(0_s));
    made.signal();
    EXPECT_TRUE(given.waitFor(1_s));
    EXPECT_FALSE(givenToo.waitFor(0_s));
    // The other side cannot use up a signal that it sent.
    given.signal();
    EXPECT_FALSE(given.waitFor(0_s));
}

TEST(HyphaSemaphore, OtherSideIsGone)
{
    std::optional<IPC::Semaphore> made { std::in_place };
    IPC::Semaphore given { made->duplicateDescriptor() };
    made->signal();
    made = std::nullopt;
    EXPECT_TRUE(given.wait());
    EXPECT_FALSE(given.wait());
    given.signal();
}

TEST(HyphaSemaphore, SignalNeverBlocks)
{
    IPC::Semaphore made;
    for (int i = 0; i < 5000; ++i)
        made.signal();
    EXPECT_TRUE(made.wait());
}

TEST(HyphaSemaphore, EventEndsWithItsSignal)
{
    auto pair = IPC::createEventSignalPair();
    pair->signal.signal();
    EXPECT_TRUE(pair->event.wait());
    EXPECT_FALSE(pair->event.waitFor(10_ms));
    {
        auto gone = WTF::move(pair->signal);
    }
    EXPECT_FALSE(pair->event.wait());
}

} // namespace TestWebKitAPI
