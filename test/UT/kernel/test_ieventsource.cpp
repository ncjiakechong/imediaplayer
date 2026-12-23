/**
 * @file test_ieventsource.cpp
 * @brief Unit tests for iEventSource
 */

#include <gtest/gtest.h>
#include <core/kernel/ieventsource.h>
#include <core/kernel/ieventdispatcher.h>
#include <core/kernel/ieventloop.h>
#include <core/kernel/ipoll.h>
#include <core/thread/isemaphore.h>
#include "thread/ieventdispatcher_generic.h"
#ifdef IBUILD_HAVE_GLIB
#include "thread/ieventdispatcher_glib.h"
#endif

#include <atomic>
#include <thread>
#include <sys/socket.h>
#include <unistd.h>

using namespace iShell;

extern bool g_testKernel;

// Test EventSource implementation
class TestEventSource : public iEventSource {
public:
    TestEventSource(iLatin1StringView name, int priority)
        : iEventSource(name, priority)
        , m_prepareCount(0)
        , m_checkCount(0)
        , m_dispatchCount(0)
        , m_prepareResult(false)
        , m_checkResult(false)
        , m_dispatchResult(true)
        , m_prepareTimeout(-1) {}

    bool prepare(xint64* timeout) override {
        ++m_prepareCount;
        if (timeout) {
            *timeout = m_prepareTimeout;
        }
        return m_prepareResult;
    }

    bool check() override {
        ++m_checkCount;
        return m_checkResult;
    }

    // Test accessors
    void setPrepareResult(bool result) { m_prepareResult = result; }
    void setCheckResult(bool result) { m_checkResult = result; }
    void setDispatchResult(bool result) { m_dispatchResult = result; }
    void setPrepareTimeout(xint64 timeout) { m_prepareTimeout = timeout; }

    int prepareCount() const { return m_prepareCount; }
    int checkCount() const { return m_checkCount; }
    int dispatchCount() const { return m_dispatchCount; }

protected:
    bool dispatch() override {
        ++m_dispatchCount;
        return m_dispatchResult;
    }

private:
    int m_prepareCount;
    int m_checkCount;
    int m_dispatchCount;
    bool m_prepareResult;
    bool m_checkResult;
    bool m_dispatchResult;
    xint64 m_prepareTimeout;
};

class EventSourceTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!g_testKernel) {
            GTEST_SKIP() << "Kernel module tests are disabled";
        }
    }
};

TEST_F(EventSourceTest, ConstructorAndBasicProperties) {
    TestEventSource source(iLatin1StringView("test-source"), 10);
    EXPECT_EQ(source.name(), iLatin1StringView("test-source"));
    EXPECT_EQ(source.priority(), 10);
    EXPECT_EQ(source.dispatcher(), nullptr);
}

class DetachingSource : public iEventSource {
public:
    DetachingSource(bool inPrepare, bool* destroyed, int* dispatched)
        : iEventSource(iLatin1StringView("detach-in-callback"), IX_PRIORITY_HIGH)
        , inPrepare(inPrepare), destroyed(destroyed), dispatched(dispatched) {}
    ~DetachingSource() override { *destroyed = true; }
    bool prepare(xint64*) override {
        if (!inPrepare) return false;
        detach();
        return inPrepare;
    }
    bool check() override {
        detach();
        return !inPrepare;
    }
    bool dispatch() override { ++*dispatched; return true; }
    bool inPrepare;
    bool* destroyed;
    int* dispatched;
};

template <typename Dispatcher>
static void expectDetachDuringPrepareOrCheck()
{
    for (bool inPrepare : {false, true}) {
        SCOPED_TRACE(inPrepare);
        Dispatcher dispatcher;
        bool destroyed = false;
        int dispatched = 0;
        DetachingSource* source = new DetachingSource(inPrepare, &destroyed, &dispatched);
        ASSERT_EQ(0, source->attach(&dispatcher));
        source->deref();
        dispatcher.processEvents(iEventLoop::AllEvents);
        EXPECT_TRUE(destroyed);
        EXPECT_EQ(0, dispatched);
    }
}

TEST_F(EventSourceTest, DetachDuringPrepareOrCheck) {
    expectDetachDuringPrepareOrCheck<iEventDispatcher_generic>();
#ifdef IBUILD_HAVE_GLIB
    expectDetachDuringPrepareOrCheck<iEventDispatcher_Glib>();
#endif
}

TEST_F(EventSourceTest, ReattachDuringCheckDispatchesOnce) {
    class ReattachingSource : public iEventSource {
    public:
        explicit ReattachingSource(int* dispatched)
            : iEventSource(iLatin1StringView("reattach-in-check"), IX_PRIORITY_HIGH)
            , dispatched(dispatched), reattached(false) {}
        bool check() override {
            if (!reattached) {
                reattached = true;
                iEventDispatcher* owner = dispatcher();
                detach();
                attach(owner);
            }
            return true;
        }
        bool dispatch() override { ++*dispatched; return true; }
        int* dispatched;
        bool reattached;
    };
    iEventDispatcher_generic dispatcher;
    int dispatched = 0;
    ReattachingSource* source = new ReattachingSource(&dispatched);
    ASSERT_EQ(0, source->attach(&dispatcher));
    dispatcher.processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(1, dispatched);
    source->detach();
    source->deref();
}

// Pure fd-driven source: does not override prepare() or check().
class SocketSource : public iEventSource {
public:
    SocketSource(int fd, int secondFd = -1, int priority = IX_PRIORITY_DEFAULT)
        : iEventSource(iLatin1StringView("socket-source"), priority)
        , dispatches(0), destroyed(nullptr) {
        first.pfd.fd = fd;
        first.pfd.events = IX_IO_IN;
        addPoll(&first);
        if (secondFd >= 0) {
            second.pfd.fd = secondFd;
            second.pfd.events = IX_IO_IN;
            addPoll(&second);
        }
    }
    ~SocketSource() override { if (destroyed) *destroyed = true; }
    bool dispatch() override {
        char byte = 0;
        if (first.pfd.revents & IX_IO_IN) (void)::read(first.pfd.fd, &byte, 1);
        if (second.pfd.revents & IX_IO_IN) (void)::read(second.pfd.fd, &byte, 1);
        first.pfd.revents = 0;
        second.pfd.revents = 0;
        ++dispatches;
        return true;
    }

    iPollFD first;
    iPollFD second;
    int dispatches;
    bool* destroyed;
};

class SocketPair {
public:
    SocketPair() { fds[0] = fds[1] = -1; ::socketpair(AF_UNIX, SOCK_STREAM, 0, fds); }
    ~SocketPair() { ::close(fds[0]); ::close(fds[1]); }
    bool makeReadable() { const char byte = 'x'; return 1 == ::write(fds[1], &byte, 1); }
    int fds[2];
};

TEST_F(EventSourceTest, FdSourceIsCheckedOnlyWhenItsFdReportsEvents) {
    iEventDispatcher_generic dispatcher;
    SocketPair pair;
    // asks for a timeout ahead of the socket source, in the same priority level
    TestEventSource* timed = new TestEventSource(iLatin1StringView("timed"), IX_PRIORITY_DEFAULT);
    timed->setPrepareTimeout(1000LL * 1000LL * 1000LL);
    SocketSource* watched = new SocketSource(pair.fds[0]);
    ASSERT_EQ(0, timed->attach(&dispatcher));
    ASSERT_EQ(0, watched->attach(&dispatcher));
    EXPECT_EQ(0, timed->prepareCount());
    EXPECT_EQ(0, timed->checkCount());
    EXPECT_EQ(0, watched->flags() & IX_EVENT_SOURCE_DEFAULT_MASK);

    for (int i = 0; i < 3; ++i)
        dispatcher.processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(IX_EVENT_SOURCE_DEFAULT_MASK, watched->flags() & IX_EVENT_SOURCE_DEFAULT_MASK);
    watched->setFlags(IX_EVENT_SOURCE_CAN_RECURSE);
    EXPECT_EQ(IX_EVENT_SOURCE_DEFAULT_MASK, watched->flags() & IX_EVENT_SOURCE_DEFAULT_MASK);
    EXPECT_EQ(0, watched->dispatches);
    EXPECT_EQ(3, timed->checkCount());

    ASSERT_TRUE(pair.makeReadable());
    dispatcher.processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(1, watched->dispatches);

    watched->detach();
    watched->deref();
    timed->detach();
    timed->deref();
}

TEST_F(EventSourceTest, CallerPriorityLimitKeepsLowerPriorityFdsQuiet) {
    iEventDispatcher_generic dispatcher;
    SocketPair transientPair, lowPair, highPair;
    SocketSource* transient = new SocketSource(transientPair.fds[0], -1, IX_PRIORITY_DEFAULT);
    SocketSource* low = new SocketSource(lowPair.fds[0], -1, IX_PRIORITY_LOW);
    SocketSource* high = new SocketSource(highPair.fds[0], -1, IX_PRIORITY_HIGH);
    TestEventSource* lowRegular = new TestEventSource(iLatin1StringView("low-regular"), IX_PRIORITY_LOW);
    lowRegular->setPrepareResult(true);

    // Detaching an fd source before the first wait must not drop siblings queued behind it.
    ASSERT_EQ(0, transient->attach(&dispatcher));
    ASSERT_EQ(0, low->attach(&dispatcher));
    ASSERT_EQ(0, high->attach(&dispatcher));
    ASSERT_EQ(0, lowRegular->attach(&dispatcher));
    ASSERT_EQ(0, transient->detach());
    transient->deref();

    ASSERT_TRUE(lowPair.makeReadable());
    ASSERT_TRUE(highPair.makeReadable());

    // Both low and high report events in the same wait(); high outranks low.
    dispatcher.processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(1, high->dispatches);
    EXPECT_EQ(0, low->dispatches);
    EXPECT_EQ(0, low->flags() & IX_EVENT_SOURCE_READY);

    for (int i = 0; i < 3; ++i)
        dispatcher.processEvents(iEventLoop::AllEvents, IX_PRIORITY_DEFAULT);
    EXPECT_EQ(0, low->dispatches);
    EXPECT_EQ(0, lowRegular->dispatchCount());

    for (int i = 0; i < 10 && low->dispatches == 0; ++i)
        dispatcher.processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(1, low->dispatches);
    EXPECT_GE(lowRegular->dispatchCount(), 1);

    lowRegular->detach();
    lowRegular->deref();
    high->detach();
    high->deref();
    low->detach();
    low->deref();
}

// The check walk holds no reference of its own: a ready fd source detached by another source's
// check() has to stay alive until the walk is over.
TEST_F(EventSourceTest, CheckMayDetachAnotherReadySource) {
    class PeerDetacherSource : public iEventSource {
    public:
        PeerDetacherSource(iEventSource* target, int* dispatches)
            : iEventSource(iLatin1StringView("peer-detacher"), IX_PRIORITY_DEFAULT)
            , target(target), dispatches(dispatches) {}
        bool check() override {
            if (target) {
                iEventSource* victim = target;
                target = nullptr;
                victim->detach();
            }
            return true;
        }
        bool dispatch() override { ++*dispatches; return true; }
        iEventSource* target;
        int* dispatches;
    };

    iEventDispatcher_generic dispatcher;
    SocketPair firstPair, secondPair;
    bool destroyed = false;
    int detacherDispatches = 0;
    SocketSource* victim = new SocketSource(firstPair.fds[0]);
    SocketSource* survivor = new SocketSource(secondPair.fds[0]);
    victim->destroyed = &destroyed;
    PeerDetacherSource* detacher = new PeerDetacherSource(victim, &detacherDispatches);

    ASSERT_EQ(0, victim->attach(&dispatcher));
    victim->deref();
    ASSERT_EQ(0, survivor->attach(&dispatcher));
    // Classify victim and survivor into fdSources first so both enter via collectReadyFd().
    dispatcher.processEvents(iEventLoop::AllEvents);
    ASSERT_EQ(0, detacher->attach(&dispatcher));

    ASSERT_TRUE(firstPair.makeReadable());
    ASSERT_TRUE(secondPair.makeReadable());

    dispatcher.processEvents(iEventLoop::AllEvents);
    EXPECT_TRUE(destroyed);
    EXPECT_EQ(1, detacherDispatches);
    EXPECT_EQ(1, survivor->dispatches);

    detacher->detach();
    detacher->deref();
    survivor->detach();
    survivor->deref();
}

TEST_F(EventSourceTest, SourceWithSeveralReadyFdsIsDispatchedOnce) {
    iEventDispatcher_generic dispatcher;
    SocketPair firstPair, secondPair;
    SocketSource* source = new SocketSource(firstPair.fds[0], secondPair.fds[0]);
    ASSERT_EQ(0, source->attach(&dispatcher));
    ASSERT_TRUE(firstPair.makeReadable());
    ASSERT_TRUE(secondPair.makeReadable());

    dispatcher.processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(1, source->dispatches);

    source->detach();
    source->deref();
}

TEST_F(EventSourceTest, PrepareOnlySourceIsDispatchedWithoutOverridingCheck) {
    class PrepareOnlySource : public iEventSource {
    public:
        PrepareOnlySource()
            : iEventSource(iLatin1StringView("prepare-only"), IX_PRIORITY_DEFAULT)
            , dispatches(0) {}
        bool prepare(xint64* timeout) override {
            if (timeout) *timeout = 0;
            return true;
        }
        bool dispatch() override { ++dispatches; return true; }
        int dispatches;
    };

    iEventDispatcher_generic dispatcher;
    PrepareOnlySource* source = new PrepareOnlySource();
    ASSERT_EQ(0, source->attach(&dispatcher));
    EXPECT_EQ(0, source->flags() & IX_EVENT_SOURCE_DEFAULT_MASK);

    for (int i = 0; i < 3; ++i)
        dispatcher.processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(3, source->dispatches);
    EXPECT_EQ(0, source->flags() & IX_EVENT_SOURCE_DEFAULT_PREPARE);

    source->detach();
    source->deref();
}

// P0 regression: a nested processEvents() during dispatch must take over sibling regular
// and fd sources that are still READY in the outer batch, instead of livelocking.
TEST_F(EventSourceTest, NestedLoopTakesOverQueuedRegularSibling) {
    class NestedWaiterSource : public iEventSource {
    public:
        NestedWaiterSource(iEventDispatcher_generic* d, int* peerDispatches)
            : iEventSource(iLatin1StringView("nested-waiter"), IX_PRIORITY_DEFAULT)
            , disp(d), peerDispatches(peerDispatches), armed(true), innerDispatched(false) {}
        bool prepare(xint64* timeout) override {
            if (timeout) *timeout = -1;
            if (!armed) return false;
            armed = false;
            return true;
        }
        bool dispatch() override {
            innerDispatched = disp->processEvents(iEventLoop::AllEvents);
            return true;
        }
        iEventDispatcher_generic* disp;
        int* peerDispatches;
        bool armed;
        bool innerDispatched;
    };

    class OneShotSource : public iEventSource {
    public:
        OneShotSource()
            : iEventSource(iLatin1StringView("one-shot-sibling"), IX_PRIORITY_DEFAULT)
            , armed(true), dispatches(0) {}
        bool prepare(xint64* timeout) override {
            if (timeout) *timeout = -1;
            if (!armed) return false;
            armed = false;
            return true;
        }
        bool dispatch() override { ++dispatches; return true; }
        bool armed;
        int dispatches;
    };

    iEventDispatcher_generic dispatcher;
    OneShotSource* peer = new OneShotSource();
    NestedWaiterSource* waiter = new NestedWaiterSource(&dispatcher, &peer->dispatches);
    ASSERT_EQ(0, waiter->attach(&dispatcher));
    ASSERT_EQ(0, peer->attach(&dispatcher));

    EXPECT_TRUE(dispatcher.processEvents(iEventLoop::AllEvents));
    EXPECT_TRUE(waiter->innerDispatched);
    EXPECT_EQ(1, peer->dispatches);

    peer->detach();
    peer->deref();
    waiter->detach();
    waiter->deref();
}

TEST_F(EventSourceTest, NestedLoopTakesOverQueuedFdSibling) {
    class NestedFdWaiterSource : public iEventSource {
    public:
        NestedFdWaiterSource(iEventDispatcher_generic* d, int* fdDispatches)
            : iEventSource(iLatin1StringView("nested-fd-waiter"), IX_PRIORITY_DEFAULT)
            , disp(d), fdDispatches(fdDispatches), armed(false), innerDispatched(false) {}
        bool prepare(xint64* timeout) override {
            if (timeout) *timeout = -1;
            if (!armed) return false;
            armed = false;
            return true;
        }
        bool dispatch() override {
            innerDispatched = disp->processEvents(iEventLoop::AllEvents);
            return true;
        }
        iEventDispatcher_generic* disp;
        int* fdDispatches;
        bool armed;
        bool innerDispatched;
    };

    iEventDispatcher_generic dispatcher;
    SocketPair pair;
    SocketSource* fdPeer = new SocketSource(pair.fds[0], -1, IX_PRIORITY_DEFAULT);
    NestedFdWaiterSource* waiter = new NestedFdWaiterSource(&dispatcher, &fdPeer->dispatches);
    ASSERT_EQ(0, waiter->attach(&dispatcher));
    ASSERT_EQ(0, fdPeer->attach(&dispatcher));

    // Move fdPeer into fdSources first so it enters via collectReadyFd().
    dispatcher.processEvents(iEventLoop::AllEvents);
    ASSERT_EQ(IX_EVENT_SOURCE_DEFAULT_MASK, fdPeer->flags() & IX_EVENT_SOURCE_DEFAULT_MASK);

    waiter->armed = true;
    ASSERT_TRUE(pair.makeReadable());
    EXPECT_TRUE(dispatcher.processEvents(iEventLoop::AllEvents));
    EXPECT_TRUE(waiter->innerDispatched);
    EXPECT_EQ(1, fdPeer->dispatches);

    fdPeer->detach();
    fdPeer->deref();
    waiter->detach();
    waiter->deref();
}

// P1-1 regression: a low-priority regular source that reports one-shot readiness in prepare()
// must keep READY when outranked by a higher-priority source in the same iteration.
TEST_F(EventSourceTest, OutrankedOneShotRegularSourceKeepsReady) {
    class OneShotPrepareSource : public iEventSource {
    public:
        OneShotPrepareSource()
            : iEventSource(iLatin1StringView("low-oneshot"), IX_PRIORITY_LOW)
            , armed(true), dispatches(0) {}
        bool prepare(xint64* timeout) override {
            if (timeout) *timeout = -1;
            if (!armed) return false;
            armed = false;
            return true;
        }
        bool dispatch() override { ++dispatches; return true; }
        bool armed;
        int dispatches;
    };

    class OneShotHighCheckSource : public iEventSource {
    public:
        OneShotHighCheckSource()
            : iEventSource(iLatin1StringView("high-check"), IX_PRIORITY_HIGH)
            , armed(true), dispatches(0) {}
        bool check() override {
            if (!armed) return false;
            armed = false;
            return true;
        }
        bool dispatch() override { ++dispatches; return true; }
        bool armed;
        int dispatches;
    };

    iEventDispatcher_generic dispatcher;
    // Drain the dispatcher's initial m_postSource wakeup (DEFAULT priority) so LOW is prepared.
    dispatcher.processEvents(iEventLoop::AllEvents);

    OneShotPrepareSource* low = new OneShotPrepareSource();
    OneShotHighCheckSource* high = new OneShotHighCheckSource();
    ASSERT_EQ(0, low->attach(&dispatcher));
    ASSERT_EQ(0, high->attach(&dispatcher));

    EXPECT_TRUE(dispatcher.processEvents(iEventLoop::AllEvents));
    EXPECT_FALSE(low->armed);
    EXPECT_EQ(1, high->dispatches);
    EXPECT_EQ(0, low->dispatches);
    EXPECT_NE(0, low->flags() & IX_EVENT_SOURCE_READY);

    EXPECT_TRUE(dispatcher.processEvents(iEventLoop::AllEvents));
    EXPECT_EQ(1, high->dispatches);
    EXPECT_EQ(1, low->dispatches);
    EXPECT_EQ(0, low->flags() & IX_EVENT_SOURCE_READY);

    high->detach();
    high->deref();
    low->detach();
    low->deref();
}

// P1-2 regression: attach() must not invoke prepare()/check() before registration,
// and a hybrid source overriding prepare() with an fd must still wake via default check().
TEST_F(EventSourceTest, AttachDoesNotInvokeUserHooksAndHybridFdSourceWorks) {
    class AttachSensitiveSource : public iEventSource {
    public:
        AttachSensitiveSource()
            : iEventSource(iLatin1StringView("attach-sensitive"), IX_PRIORITY_DEFAULT)
            , armed(true), sawNullDispatcher(false), dispatches(0) {}
        bool prepare(xint64* timeout) override {
            if (timeout) *timeout = -1;
            if (!dispatcher()) sawNullDispatcher = true;
            if (!armed) return false;
            armed = false;
            return true;
        }
        bool check() override {
            if (!dispatcher()) sawNullDispatcher = true;
            return false;
        }
        bool dispatch() override { ++dispatches; return true; }
        bool armed;
        bool sawNullDispatcher;
        int dispatches;
    };

    class HybridPrepareFdSource : public iEventSource {
    public:
        explicit HybridPrepareFdSource(int fd)
            : iEventSource(iLatin1StringView("hybrid-fd"), IX_PRIORITY_DEFAULT)
            , prepareCalls(0), dispatches(0) {
            pollFd.pfd.fd = fd;
            pollFd.pfd.events = IX_IO_IN;
            addPoll(&pollFd);
        }
        bool prepare(xint64* timeout) override {
            if (timeout) *timeout = -1;
            ++prepareCalls;
            return false;
        }
        bool dispatch() override {
            char byte = 0;
            if (pollFd.pfd.revents & IX_IO_IN) (void)::read(pollFd.pfd.fd, &byte, 1);
            pollFd.pfd.revents = 0;
            ++dispatches;
            return true;
        }
        iPollFD pollFd;
        int prepareCalls;
        int dispatches;
    };

    iEventDispatcher_generic dispatcher;
    AttachSensitiveSource* oneShot = new AttachSensitiveSource();
    SocketPair pair;
    HybridPrepareFdSource* hybrid = new HybridPrepareFdSource(pair.fds[0]);

    ASSERT_EQ(0, oneShot->attach(&dispatcher));
    ASSERT_EQ(0, hybrid->attach(&dispatcher));
    EXPECT_FALSE(oneShot->sawNullDispatcher);
    EXPECT_TRUE(oneShot->armed);
    EXPECT_EQ(0, hybrid->prepareCalls);

    EXPECT_TRUE(dispatcher.processEvents(iEventLoop::AllEvents));
    EXPECT_EQ(1, oneShot->dispatches);
    EXPECT_FALSE(oneShot->sawNullDispatcher);
    EXPECT_EQ(0, hybrid->dispatches);

    // Run one idle iteration so hybrid's default check() is discovered; it must remain in regularSources.
    dispatcher.processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(IX_EVENT_SOURCE_DEFAULT_CHECK, hybrid->flags() & IX_EVENT_SOURCE_DEFAULT_MASK);

    ASSERT_TRUE(pair.makeReadable());
    EXPECT_TRUE(dispatcher.processEvents(iEventLoop::AllEvents));
    EXPECT_EQ(1, hybrid->dispatches);
    EXPECT_GE(hybrid->prepareCalls, 3);

    hybrid->detach();
    hybrid->deref();
    oneShot->detach();
    oneShot->deref();
}

TEST_F(EventSourceTest, RefCounting) {
    TestEventSource source(iLatin1StringView("test-ref"), 0);
    EXPECT_TRUE(source.ref());
    EXPECT_TRUE(source.ref());
    EXPECT_TRUE(source.deref());
    EXPECT_TRUE(source.deref());
}

TEST_F(EventSourceTest, FlagsManipulation) {
    TestEventSource source(iLatin1StringView("test-flags"), 0);
    EXPECT_EQ(source.flags(), 0);

    source.setFlags(IX_EVENT_SOURCE_READY);
    EXPECT_EQ(source.flags(), IX_EVENT_SOURCE_READY);

    source.setFlags(IX_EVENT_SOURCE_READY | IX_EVENT_SOURCE_CAN_RECURSE);
    EXPECT_EQ(source.flags(), IX_EVENT_SOURCE_READY | IX_EVENT_SOURCE_CAN_RECURSE);
}

TEST_F(EventSourceTest, PrepareMethod) {
    TestEventSource source(iLatin1StringView("test-prepare"), 0);
    xint64 timeout = 0;

    // Test default prepare (returns false)
    EXPECT_FALSE(source.detectablePrepare(&timeout));
    EXPECT_EQ(source.prepareCount(), 1);

    // Test prepare with custom result
    source.setPrepareResult(true);
    source.setPrepareTimeout(1000);
    EXPECT_TRUE(source.detectablePrepare(&timeout));
    EXPECT_EQ(timeout, 1000);
    EXPECT_EQ(source.prepareCount(), 2);
}

TEST_F(EventSourceTest, CheckMethod) {
    TestEventSource source(iLatin1StringView("test-check"), 0);

    // Test default check (returns false)
    EXPECT_FALSE(source.detectableCheck());
    EXPECT_EQ(source.checkCount(), 1);

    // Test check with custom result
    source.setCheckResult(true);
    EXPECT_TRUE(source.detectableCheck());
    EXPECT_EQ(source.checkCount(), 2);
}

TEST_F(EventSourceTest, DispatchCounting) {
    TestEventSource source(iLatin1StringView("test-dispatch"), 0);
    source.setCheckResult(true);

    // Dispatch is protected, but detectableDispatch calls it
    EXPECT_EQ(source.dispatchCount(), 0);
    source.detectableDispatch();
    EXPECT_EQ(source.dispatchCount(), 1);
}

TEST_F(EventSourceTest, PriorityLevels) {
    TestEventSource lowPriority(iLatin1StringView("low"), -10);
    TestEventSource normalPriority(iLatin1StringView("normal"), 0);
    TestEventSource highPriority(iLatin1StringView("high"), 100);

    EXPECT_EQ(lowPriority.priority(), -10);
    EXPECT_EQ(normalPriority.priority(), 0);
    EXPECT_EQ(highPriority.priority(), 100);
}

TEST_F(EventSourceTest, MultiplePrepareCalls) {
    TestEventSource source(iLatin1StringView("test-multi-prepare"), 0);

    for (int i = 0; i < 5; ++i) {
        source.detectablePrepare(nullptr);
    }
    EXPECT_EQ(source.prepareCount(), 5);
}

TEST_F(EventSourceTest, MultipleCheckCalls) {
    TestEventSource source(iLatin1StringView("test-multi-check"), 0);

    for (int i = 0; i < 5; ++i) {
        source.detectableCheck();
    }
    EXPECT_EQ(source.checkCount(), 5);
}

TEST_F(EventSourceTest, PrepareWithNullTimeout) {
    TestEventSource source(iLatin1StringView("test-null-timeout"), 0);
    source.setPrepareTimeout(5000);

    // Should not crash with null timeout pointer
    EXPECT_FALSE(source.detectablePrepare(nullptr));
    EXPECT_EQ(source.prepareCount(), 1);
}

TEST_F(EventSourceTest, NameComparison) {
    TestEventSource source1(iLatin1StringView("source-a"), 0);
    TestEventSource source2(iLatin1StringView("source-b"), 0);

    EXPECT_NE(source1.name(), source2.name());
    EXPECT_EQ(source1.name(), iLatin1StringView("source-a"));
}

TEST_F(EventSourceTest, DetectableDispatchReturnsDispatchResult) {
    TestEventSource source(iLatin1StringView("test-dispatch-result"), 0);

    source.setDispatchResult(true);
    EXPECT_TRUE(source.detectableDispatch());

    source.setDispatchResult(false);
    EXPECT_FALSE(source.detectableDispatch());
}

// Test poll FD management without dispatcher
TEST_F(EventSourceTest, AddPollWithoutDispatcher) {
    TestEventSource source(iLatin1StringView("test-add-poll"), 0);
    iPollFD fd;
    fd.pfd.fd = 1;
    fd.pfd.events = IX_IO_IN;
    fd.pfd.revents = 0;

    EXPECT_EQ(source.dispatcher(), nullptr);
    EXPECT_EQ(source.addPoll(&fd), 0);
}

TEST_F(EventSourceTest, RemovePollWithoutDispatcher) {
    TestEventSource source(iLatin1StringView("test-remove-poll"), 0);
    iPollFD fd1, fd2;
    fd1.pfd.fd = 1;
    fd1.pfd.events = IX_IO_IN;
    fd2.pfd.fd = 2;
    fd2.pfd.events = IX_IO_OUT;

    source.addPoll(&fd1);
    source.addPoll(&fd2);

    EXPECT_EQ(source.removePoll(&fd1), 0);
    EXPECT_EQ(source.removePoll(&fd2), 0);
}

TEST_F(EventSourceTest, UpdatePollWithoutDispatcher) {
    TestEventSource source(iLatin1StringView("test-update-poll"), 0);
    iPollFD fd;
    fd.pfd.fd = 1;
    fd.pfd.events = IX_IO_IN;

    source.addPoll(&fd);

    // Update poll events
    fd.pfd.events = IX_IO_OUT;
    EXPECT_EQ(source.updatePoll(&fd), 0);
}

TEST_F(EventSourceTest, AddMultiplePolls) {
    TestEventSource source(iLatin1StringView("test-multi-polls"), 0);
    iPollFD fds[5];

    for (int i = 0; i < 5; ++i) {
        fds[i].pfd.fd = i + 1;
        fds[i].pfd.events = IX_IO_IN;
        EXPECT_EQ(source.addPoll(&fds[i]), 0);
    }
}

TEST_F(EventSourceTest, RemoveNonExistentPoll) {
    TestEventSource source(iLatin1StringView("test-remove-nonexistent"), 0);
    iPollFD fd;
    fd.pfd.fd = 999;
    fd.pfd.events = IX_IO_IN;

    // Should not crash when removing non-existent poll
    EXPECT_EQ(source.removePoll(&fd), 0);
}

// Test attach to invalid dispatcher
TEST_F(EventSourceTest, AttachToNullDispatcher) {
    TestEventSource source(iLatin1StringView("test-null-dispatcher"), 0);

    int result = source.attach(nullptr);
    EXPECT_EQ(result, -1);
    EXPECT_EQ(source.dispatcher(), nullptr);
}

// Test detach without dispatcher
TEST_F(EventSourceTest, DetachWithoutDispatcher) {
    TestEventSource source(iLatin1StringView("test-detach-null"), 0);

    EXPECT_EQ(source.dispatcher(), nullptr);
    int result = source.detach();
    EXPECT_EQ(result, -1);
}

// Test destructor behavior
TEST_F(EventSourceTest, DestructorWithoutDispatcher) {
    TestEventSource* source = new TestEventSource(
        iLatin1StringView("test-destructor"), 0);

    EXPECT_EQ(source->dispatcher(), nullptr);
    delete source;  // Should not crash
}

// Test zero timeout in prepare
TEST_F(EventSourceTest, PrepareWithZeroTimeout) {
    TestEventSource source(iLatin1StringView("test-zero-timeout"), 0);
    source.setPrepareTimeout(0);

    xint64 timeout = -1;
    source.detectablePrepare(&timeout);
    EXPECT_EQ(timeout, 0);
}

// Test negative timeout in prepare
TEST_F(EventSourceTest, PrepareWithNegativeTimeout) {
    TestEventSource source(iLatin1StringView("test-neg-timeout"), 0);
    source.setPrepareTimeout(-5000);

    xint64 timeout = 0;
    source.detectablePrepare(&timeout);
    EXPECT_EQ(timeout, -5000);
}

// Test large timeout value
TEST_F(EventSourceTest, PrepareWithLargeTimeout) {
    TestEventSource source(iLatin1StringView("test-large-timeout"), 0);
    xint64 largeTimeout = 9999999999LL;
    source.setPrepareTimeout(largeTimeout);

    xint64 timeout = 0;
    source.detectablePrepare(&timeout);
    EXPECT_EQ(timeout, largeTimeout);
}

// Test empty name
TEST_F(EventSourceTest, EmptyName) {
    TestEventSource source(iLatin1StringView(""), 0);
    EXPECT_EQ(source.name().size(), 0u);
}

// Test negative priority
TEST_F(EventSourceTest, NegativePriority) {
    TestEventSource source(iLatin1StringView("negative-priority"), -100);
    EXPECT_EQ(source.priority(), -100);
}

// Test large positive priority
TEST_F(EventSourceTest, LargePriority) {
    TestEventSource source(iLatin1StringView("large-priority"), 999999);
    EXPECT_EQ(source.priority(), 999999);
}

// Test alternating prepare results
TEST_F(EventSourceTest, AlternatingPrepareResults) {
    TestEventSource source(iLatin1StringView("test-alternating"), 0);

    source.setPrepareResult(true);
    EXPECT_TRUE(source.detectablePrepare(nullptr));

    source.setPrepareResult(false);
    EXPECT_FALSE(source.detectablePrepare(nullptr));

    source.setPrepareResult(true);
    EXPECT_TRUE(source.detectablePrepare(nullptr));
}

// Test alternating check results
TEST_F(EventSourceTest, AlternatingCheckResults) {
    TestEventSource source(iLatin1StringView("test-alternating-check"), 0);

    source.setCheckResult(false);
    EXPECT_FALSE(source.detectableCheck());

    source.setCheckResult(true);
    EXPECT_TRUE(source.detectableCheck());

    source.setCheckResult(false);
    EXPECT_FALSE(source.detectableCheck());
}

// Test flags combinations
TEST_F(EventSourceTest, FlagsCombinations) {
    TestEventSource source(iLatin1StringView("test-flags-combo"), 0);

    // All flags set
    int allFlags = IX_EVENT_SOURCE_READY | IX_EVENT_SOURCE_CAN_RECURSE | IX_EVENT_SOURCE_BLOCKED;
    source.setFlags(allFlags);
    EXPECT_EQ(source.flags(), allFlags);

    // Clear flags
    source.setFlags(0);
    EXPECT_EQ(source.flags(), 0);

    // Set only BLOCKED
    source.setFlags(IX_EVENT_SOURCE_BLOCKED);
    EXPECT_EQ(source.flags(), IX_EVENT_SOURCE_BLOCKED);
}

// Test multiple ref/deref cycles
TEST_F(EventSourceTest, MultipleRefDerefCycles) {
    TestEventSource source(iLatin1StringView("test-ref-cycles"), 0);

    // Increase ref count
    source.ref();
    source.ref();
    source.ref();

    // Decrease ref count
    EXPECT_TRUE(source.deref());
    EXPECT_TRUE(source.deref());
    EXPECT_TRUE(source.deref());
}

// Test poll with different event types
TEST_F(EventSourceTest, PollWithDifferentEventTypes) {
    TestEventSource source(iLatin1StringView("test-poll-events"), 0);

    iPollFD fd1, fd2, fd3;
    fd1.pfd.fd = 1;
    fd1.pfd.events = IX_IO_IN;
    fd2.pfd.fd = 2;
    fd2.pfd.events = IX_IO_OUT;
    fd3.pfd.fd = 3;
    fd3.pfd.events = IX_IO_IN | IX_IO_OUT;

    source.addPoll(&fd1);
    source.addPoll(&fd2);
    source.addPoll(&fd3);

    source.removePoll(&fd2);
}

// Test name with special characters
TEST_F(EventSourceTest, NameWithSpecialChars) {
    TestEventSource source(iLatin1StringView("test-source-123!@#"), 5);
    EXPECT_EQ(source.name(), iLatin1StringView("test-source-123!@#"));
}

// Test long name
TEST_F(EventSourceTest, LongName) {
    iByteArray longName;
    for (int i = 0; i < 100; ++i) {
        longName.append("test");
    }
    TestEventSource source(iLatin1StringView(longName.constData()), 0);
    EXPECT_EQ(source.name().size(), 400u);
}

// Subclass that does NOT override the virtuals, exercising the base defaults.
class DefaultEventSource : public iEventSource {
public:
    DefaultEventSource() : iEventSource(iLatin1StringView("default"), 0) {}
    bool callPrepare() { xint64 t = -1; return detectablePrepare(&t); }
    bool callCheck() { return detectableCheck(); }
    bool callDispatch() { return detectableDispatch(); }
};

TEST_F(EventSourceTest, BaseVirtualDefaults) {
    DefaultEventSource src;
    EXPECT_FALSE(src.callPrepare());
    EXPECT_FALSE(src.callCheck());
    EXPECT_TRUE(src.callDispatch());
}

template <typename Dispatcher>
static void expectPendingInterruptSemantics() {
    Dispatcher dispatcher;
    TestEventSource source(iLatin1StringView("always-ready"), IX_PRIORITY_HIGH);
    source.setPrepareResult(true);
    ASSERT_EQ(0, source.attach(&dispatcher));

    dispatcher.interrupt();
    EXPECT_FALSE(dispatcher.processEvents(iEventLoop::WaitForMoreEvents, IX_PRIORITY_HIGH));
    EXPECT_EQ(0, source.dispatchCount());
    EXPECT_TRUE(dispatcher.processEvents(iEventLoop::WaitForMoreEvents, IX_PRIORITY_HIGH));

    dispatcher.interrupt();
    EXPECT_TRUE(dispatcher.processEvents(iEventLoop::AllEvents, IX_PRIORITY_HIGH));
    EXPECT_TRUE(dispatcher.processEvents(iEventLoop::WaitForMoreEvents, IX_PRIORITY_HIGH));
    EXPECT_EQ(3, source.dispatchCount());
    EXPECT_EQ(0, source.detach());
}

TEST_F(EventSourceTest, PendingInterruptStopsOneWaitButDoesNotSkipNonBlockingDispatch) {
    expectPendingInterruptSemantics<iEventDispatcher_generic>();
#ifdef IBUILD_HAVE_GLIB
    expectPendingInterruptSemantics<iEventDispatcher_Glib>();
#endif
}

#ifdef IBUILD_HAVE_GLIB
namespace {

struct GlibPollProbe {
    static thread_local GlibPollProbe* active;
    iSemaphore entered;
    gint ready = -1;

    static gint poll(GPollFD* fds, guint count, gint timeout) {
        if (timeout != 0)
            active->entered.release();
        // Bound the test even if the interrupt never reaches this poll.
        return active->ready = g_poll(fds, count, timeout < 0 ? 1000 : timeout);
    }
};

thread_local GlibPollProbe* GlibPollProbe::active = nullptr;

} // namespace

TEST_F(EventSourceTest, GlibInterruptWakesFilteredPollAndLeavesNativeLoopIdle) {
    // Use a private GLib context without other tests' sources.
    std::thread owner([] {
        GlibPollProbe probe;
        iEventDispatcher_Glib dispatcher;
        GMainContext* context = g_main_context_get_thread_default();
        ASSERT_NE(nullptr, context);
        dispatcher.processEvents(iEventLoop::AllEvents);
        GlibPollProbe::active = &probe;
        g_main_context_set_poll_func(context, GlibPollProbe::poll);

        std::thread stopper([&] {
            EXPECT_TRUE(probe.entered.tryAcquire(1, 3000));
            dispatcher.interrupt();
        });
        EXPECT_FALSE(dispatcher.processEvents(iEventLoop::WaitForMoreEvents, IX_PRIORITY_HIGH));
        stopper.join();
        EXPECT_GT(probe.ready, 0);

        // A pending interrupt can return without polling. A native iteration
        // must consume GLib's own wakeup without finding a stuck extra fd.
        dispatcher.interrupt();
        EXPECT_FALSE(dispatcher.processEvents(iEventLoop::WaitForMoreEvents, IX_PRIORITY_HIGH));
        g_main_context_iteration(context, FALSE);
        probe.ready = -1;
        EXPECT_FALSE(g_main_context_iteration(context, FALSE));
        EXPECT_EQ(0, probe.ready);

        SocketPair pair;
        ASSERT_TRUE(pair.makeReadable());
        SocketSource source(pair.fds[0], -1, IX_PRIORITY_HIGH);
        ASSERT_EQ(0, source.attach(&dispatcher));
        EXPECT_TRUE(dispatcher.processEvents(iEventLoop::AllEvents, IX_PRIORITY_HIGH));
        EXPECT_EQ(1, source.dispatches);
        EXPECT_EQ(0, source.detach());
    });
    owner.join();
}
#endif

TEST_F(EventSourceTest, ExitBreaksOutUnderHighPriorityFilter) {
    struct HighProbe : public iEventSource {
        HighProbe() : iEventSource(iLatin1StringView("high-probe"), IX_PRIORITY_HIGH) {}
        iSemaphore entered;
        bool first = true;
        bool prepare(xint64*) override {
            if (first) {
                first = false;
                entered.release();
            }
            return false;
        }
        bool check() override { return false; }
    };

    iEventDispatcher* dispatcher = iEventDispatcher::instance();
    ASSERT_NE(nullptr, dispatcher);
    HighProbe probe;
    ASSERT_EQ(0, probe.attach(dispatcher));

    iEventLoop loop;
    std::thread stopper([&] {
        ASSERT_TRUE(probe.entered.tryAcquire(1, 3000));
        loop.exit(17);
    });

    EXPECT_EQ(17, loop.exec(iEventLoop::AllEvents, IX_PRIORITY_HIGH));
    stopper.join();
    EXPECT_EQ(0, probe.detach());
}
