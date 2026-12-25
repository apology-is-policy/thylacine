#include "config.h"
#include <array>
#include <atomic>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/resource.h>
#include <unistd.h>
#include <wtf/RedBlackTree.h>
#include <wtf/RunLoop.h>
#include <wtf/Threading.h>
#include <wtf/UniStdExtras.h>
#include <wtf/WorkQueue.h>
#include <wtf/generic/DescriptorMonitor.h>
#include <wtf/threads/BinarySemaphore.h>

using namespace WTF;

struct Pipe {
    std::array<int, 2> end;
    Pipe() { RELEASE_ASSERT(!pipe(end.data())); setNonBlock(end[0]); setNonBlock(end[1]); }
    ~Pipe() { closeReader(); closeWriter(); }
    void put(const char* s = "x") { RELEASE_ASSERT(write(end[1], s, 1) == 1); }
    bool take() { char c; return read(end[0], &c, 1) == 1; }
    void closeReader() { if (end[0] >= 0) close(std::exchange(end[0], -1)); }
    void closeWriter() { if (end[1] >= 0) close(std::exchange(end[1], -1)); }
};

static void onQueue(WorkQueue& q, Function<void()>&& f)
{
    BinarySemaphore done;
    q.dispatch([&] { f(); done.signal(); });
    done.wait();
}

static double cpuSeconds()
{
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

TEST(DescriptorMonitor, CallsWhenReady)
{
    auto queue = WorkQueue::create("q"_s);
    Pipe p;
    DescriptorMonitor m;
    BinarySemaphore got;
    std::atomic<int> calls { 0 };
    onQueue(queue, [&] {
        m.start(p.end[0], POLLIN, queue->runLoop(), [&](short revents) {
            EXPECT_EQ(revents, POLLIN);
            EXPECT_TRUE(queue->runLoop().isCurrent());
            EXPECT_TRUE(p.take());
            ++calls;
            got.signal();
        });
    });
    EXPECT_FALSE(got.waitFor(20_ms));
    for (int i = 0; i < 200; ++i) {
        p.put();
        got.wait();
    }
    EXPECT_EQ(calls, 200);
    onQueue(queue, [&] { m.stop(); EXPECT_FALSE(m.isActive()); });
    p.put();
    EXPECT_FALSE(got.waitFor(20_ms));
}

TEST(DescriptorMonitor, TasksAndTimersStillRun)
{
    auto queue = WorkQueue::create("q"_s);
    Pipe p;
    DescriptorMonitor m;
    onQueue(queue, [&] { m.start(p.end[0], POLLIN, queue->runLoop(), [&](short) { ADD_FAILURE(); }); });
    double cpu = cpuSeconds();
    for (int i = 0; i < 2000; ++i)
        onQueue(queue, [] { });
    for (int i = 0; i < 20; ++i) {
        BinarySemaphore fired;
        auto start = MonotonicTime::now();
        queue->dispatchAfter(5_ms, [&] { fired.signal(); });
        fired.wait();
        EXPECT_GE((MonotonicTime::now() - start).milliseconds(), 5);
    }
    WTF::sleep(200_ms);
    // An idle loop that watches a descriptor sleeps.
    double before = cpuSeconds();
    WTF::sleep(200_ms);
    EXPECT_LT(cpuSeconds() - before, 0.02);
    (void)cpu;
    onQueue(queue, [&] { m.stop(); });
}

TEST(DescriptorMonitor, WakesFromManyThreads)
{
    auto queue = WorkQueue::create("q"_s);
    Pipe p;
    DescriptorMonitor m;
    std::atomic<unsigned> taken { 0 }, ran { 0 };
    onQueue(queue, [&] { m.start(p.end[0], POLLIN, queue->runLoop(), [&](short) { while (p.take()) ++taken; }); });
    Vector<Ref<Thread>> threads;
    for (int t = 0; t < 4; ++t) {
        threads.append(Thread::create("t"_s, [&] {
            for (int i = 0; i < 5000; ++i) {
                BinarySemaphore done;
                if (i % 8 == 0)
                    p.put();
                queue->dispatch([&] { ++ran; done.signal(); });
                done.wait();
            }
        }));
    }
    for (auto& t : threads)
        t->waitForCompletion();
    EXPECT_EQ(ran, 20000u);
    for (int i = 0; i < 1000 && taken != 2500; ++i)
        WTF::sleep(1_ms);
    EXPECT_EQ(taken, 2500u);
    onQueue(queue, [&] { m.stop(); });
}

// A flood of tasks does not keep a ready descriptor waiting.
TEST(DescriptorMonitor, ReadyBesideAFloodOfTasks)
{
    auto queue = WorkQueue::create("q"_s);
    Pipe p;
    DescriptorMonitor m;
    BinarySemaphore got;
    std::atomic<bool> stop { false };
    onQueue(queue, [&] { m.start(p.end[0], POLLIN, queue->runLoop(), [&](short) { p.take(); got.signal(); }); });
    std::function<void()> again = [&] { if (!stop) queue->dispatch([&] { again(); }); };
    queue->dispatch([&] { again(); });
    p.put();
    EXPECT_TRUE(got.waitFor(5_s));
    stop = true;
    onQueue(queue, [&] { m.stop(); });
    onQueue(queue, [] { });
}

struct Owner : ThreadSafeRefCounted<Owner> {
    static inline std::atomic<int> alive { 0 };
    Owner() { ++alive; }
    ~Owner() { --alive; }
    DescriptorMonitor monitor;
};

// The callback holds the last reference to the monitor's owner and stops it.
TEST(DescriptorMonitor, StopsItselfInTheCallback)
{
    auto queue = WorkQueue::create("q"_s);
    for (int i = 0; i < 50; ++i) {
        Pipe p;
        BinarySemaphore done;
        queue->dispatch([&] {
            Ref owner = adoptRef(*new Owner);
            auto* raw = owner.ptr();
            raw->monitor.start(p.end[0], POLLIN, queue->runLoop(), [owner = WTF::move(owner), &done](short) {
                owner->monitor.stop();
                EXPECT_EQ(owner->refCount(), 1u);
                done.signal();
            });
        });
        p.put();
        done.wait();
        onQueue(queue, [] { });
        EXPECT_EQ(Owner::alive, 0);
    }
}

// Both are ready in the same turn: the first to run stops the other, which must not run.
TEST(DescriptorMonitor, StopsAnotherThatIsReady)
{
    auto queue = WorkQueue::create("q"_s);
    Pipe a, b;
    DescriptorMonitor ma, mb;
    std::atomic<int> calls { 0 };
    a.put();
    b.put();
    onQueue(queue, [&] {
        ma.start(a.end[0], POLLIN, queue->runLoop(), [&](short) { ++calls; ma.stop(); mb.stop(); });
        mb.start(b.end[0], POLLIN, queue->runLoop(), [&](short) { ++calls; ma.stop(); mb.stop(); });
    });
    WTF::sleep(20_ms);
    onQueue(queue, [] { });
    EXPECT_EQ(calls, 1);
}

TEST(DescriptorMonitor, RestartInTheCallback)
{
    auto queue = WorkQueue::create("q"_s);
    Pipe a, b;
    DescriptorMonitor m;
    BinarySemaphore got;
    a.put();
    onQueue(queue, [&] {
        m.start(a.end[0], POLLIN, queue->runLoop(), [&](short) {
            m.start(b.end[0], POLLIN, queue->runLoop(), [&](short) { b.take(); got.signal(); });
        });
    });
    EXPECT_FALSE(got.waitFor(20_ms));
    b.put();
    EXPECT_TRUE(got.waitFor(5_s));
    onQueue(queue, [&] { m.stop(); });
}

TEST(DescriptorMonitor, HangUpArrivesUnasked)
{
    auto queue = WorkQueue::create("q"_s);
    Pipe p;
    DescriptorMonitor m;
    BinarySemaphore got;
    onQueue(queue, [&] { m.start(p.end[0], 0, queue->runLoop(), [&](short r) { EXPECT_TRUE(r & POLLHUP); m.stop(); got.signal(); }); });
    EXPECT_FALSE(got.waitFor(20_ms));
    p.closeWriter();
    EXPECT_TRUE(got.waitFor(5_s));
}

TEST(DescriptorMonitor, WritableAfterAFullQueue)
{
    auto queue = WorkQueue::create("q"_s);
    Pipe p;
    char block[4096] = { };
    while (write(p.end[1], block, sizeof(block)) > 0) { }
    DescriptorMonitor m;
    BinarySemaphore got;
    onQueue(queue, [&] { m.start(p.end[1], POLLOUT, queue->runLoop(), [&](short) { m.stop(); got.signal(); }); });
    EXPECT_FALSE(got.waitFor(20_ms));
    while (read(p.end[0], block, sizeof(block)) > 0) { }
    EXPECT_TRUE(got.waitFor(5_s));
}

// A nested loop inside a callback serves the other descriptors, and not the one it is inside.
TEST(DescriptorMonitor, NestedLoop)
{
    Pipe a, b;
    DescriptorMonitor ma, mb;
    int inA = 0, inB = 0;
    a.put();
    auto& loop = RunLoop::mainSingleton();
    ma.start(a.end[0], POLLIN, loop, [&](short) {
        if (++inA > 1)
            return;
        b.put();
        while (!inB)
            RunLoop::cycle();
        a.take();
        ma.stop();
        loop.stop();
    });
    mb.start(b.end[0], POLLIN, loop, [&](short) { b.take(); ++inB; });
    RunLoop::run();
    EXPECT_EQ(inA, 1);
    EXPECT_EQ(inB, 1);
    mb.stop();
}

TEST(DescriptorMonitor, QueueGoesAwayWhileItsLoopPolls)
{
    for (int i = 0; i < 200; ++i) {
        Pipe p;
        DescriptorMonitor m;
        auto queue = WorkQueue::create("q"_s);
        onQueue(queue, [&] { m.start(p.end[0], POLLIN, queue->runLoop(), [&](short) { }); });
        if (i & 1)
            WTF::sleep(100_us);
        onQueue(queue, [&] { m.stop(); });
    }
}

class TreeNode final : public RedBlackTree<TreeNode, int>::ThreadSafeNode {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(TreeNode);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(TreeNode);
public:
    explicit TreeNode(int key) : m_key(key) { }
    int key() const { return m_key; }
private:
    int m_key;
};

// A node that was removed may outlive those that were below it.
TEST(RedBlackTree, RemovedNodeHoldsNoOther)
{
    RedBlackTree<TreeNode, int> tree;
    std::array<std::unique_ptr<TreeNode>, 3> nodes;
    for (int i = 0; i < 3; ++i) {
        nodes[i] = makeUnique<TreeNode>(i);
        tree.insert(nodes[i].get());
    }
    for (int i : { 1, 0, 2 })
        tree.remove(nodes[i].get());
    EXPECT_TRUE(tree.isEmpty());
    for (int i : { 0, 2, 1 })
        nodes[i] = nullptr;
}

TEST(RunLoopTimer, OutlivesTheOneAfterIt)
{
    auto queue = WorkQueue::create("q"_s);
    BinarySemaphore fired;
    RunLoop::Timer first { Ref { queue->runLoop() }, "first"_s, [&] { fired.signal(); } };
    {
        RunLoop::Timer second { Ref { queue->runLoop() }, "second"_s, [] { } };
        onQueue(queue, [&] {
            first.startOneShot(5_ms);
            second.startOneShot(10_s);
        });
        fired.wait();
        onQueue(queue, [&] { second.stop(); });
    }
}
