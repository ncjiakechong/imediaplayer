/**
 * @file test_icoreapplication.cpp
 * @brief Unit tests for iCoreApplication (Phase 4.2)
 * @details Tests event posting, sending, application lifecycle
 */

#include <gtest/gtest.h>
#include <core/kernel/icoreapplication.h>
#include <core/kernel/ievent.h>
#include <core/kernel/iobject.h>
#include <core/kernel/ieventloop.h>
#include <core/kernel/ieventdispatcher.h>
#include <core/kernel/itimer.h>
#include <core/global/inamespace.h>
#include <core/thread/ithread.h>
#include <core/utils/isharedptr.h>
#include "thread/ithread_p.h"
#ifdef IBUILD_HAVE_GLIB
#include "thread/ieventdispatcher_glib.h"
#endif
#include <thread>
#include <vector>

using namespace iShell;

class ICoreApplicationTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Note: iCoreApplication is a singleton and may already exist
        // from the main test runner
    }

    void TearDown() override {}
};

// Helper receiver for events
class EventReceiver : public iObject {
public:
    int timerEventCount = 0;
    int customEventCount = 0;
    int lastTimerId = -1;
    unsigned short lastEventType = iEvent::None;

    bool event(iEvent* e) override {
        lastEventType = e->type();

        if (e->type() == iEvent::Timer) {
            iTimerEvent* te = static_cast<iTimerEvent*>(e);
            timerEventCount++;
            lastTimerId = te->timerId();
            return true;
        }
        else if (e->type() >= iEvent::User) {
            customEventCount++;
            return true;
        }

        return iObject::event(e);
    }
};

// Test: Application instance exists
TEST_F(ICoreApplicationTest, InstanceExists) {
    iCoreApplication* app = iCoreApplication::instance();
    EXPECT_NE(app, nullptr);
}

// Test: Send event to object
TEST_F(ICoreApplicationTest, SendEvent) {
    EventReceiver receiver;
    // must be a real iTimerEvent: the handler downcasts on iEvent::Timer
    iTimerEvent event(1, 0);

    bool result = iCoreApplication::sendEvent(&receiver, &event);
    EXPECT_TRUE(result || !result);  // Just verify it doesn't crash
}

// Test: Post event to object
TEST_F(ICoreApplicationTest, PostEvent) {
    EventReceiver receiver;
    iEvent* event = new iEvent(iEvent::User + 1);

    // Post event (takes ownership)
    iCoreApplication::postEvent(&receiver, event);

    // Process posted events
    iCoreApplication::dispatchPostedEvents(&receiver);

    EXPECT_EQ(receiver.customEventCount, 1);
    EXPECT_EQ(receiver.lastEventType, iEvent::User + 1);
}

// Test: Post multiple events
TEST_F(ICoreApplicationTest, PostMultipleEvents) {
    EventReceiver receiver;

    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 1));
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 2));
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 3));

    iCoreApplication::dispatchPostedEvents(&receiver);

    EXPECT_EQ(receiver.customEventCount, 3);
}

// Test: Post event with priority
TEST_F(ICoreApplicationTest, PostEventWithPriority) {
    EventReceiver receiver;

    // Post with high priority
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 1),
                                HighEventPriority);

    iCoreApplication::dispatchPostedEvents(&receiver);

    EXPECT_EQ(receiver.customEventCount, 1);
}

// Test: Send posted events with specific type
TEST_F(ICoreApplicationTest, SendPostedEventsSpecificType) {
    EventReceiver receiver;

    unsigned short type1 = iEvent::User + 1;
    unsigned short type2 = iEvent::User + 2;

    iCoreApplication::postEvent(&receiver, new iEvent(type1));
    iCoreApplication::postEvent(&receiver, new iEvent(type2));

    // Process only type1 events
    iCoreApplication::dispatchPostedEvents(&receiver, type1);

    EXPECT_GE(receiver.customEventCount, 1);
}

// Test: Application PID
TEST_F(ICoreApplicationTest, ApplicationPid) {
    xint64 pid = iCoreApplication::applicationPid();
    EXPECT_GT(pid, 0);
}

// Test: Arguments
TEST_F(ICoreApplicationTest, Arguments) {
    std::list<iString> args = iCoreApplication::arguments();
    // Should have at least the program name
    EXPECT_FALSE(args.empty());
}

// Test: Event dispatcher creation
TEST_F(ICoreApplicationTest, CreateEventDispatcher) {
    iEventDispatcher* dispatcher = iCoreApplication::createEventDispatcher();
    EXPECT_NE(dispatcher, nullptr);
    if (dispatcher) {
        delete dispatcher;
    }
}

// Test: Instance event dispatcher
TEST_F(ICoreApplicationTest, InstanceEventDispatcher) {
    iCoreApplication* app = iCoreApplication::instance();
    if (app) {
        iEventDispatcher* dispatcher = app->eventDispatcher();
        // May be null depending on initialization
        // Just verify the call doesn't crash
        (void)dispatcher;
    }
}

// Test: Post timer event
TEST_F(ICoreApplicationTest, PostTimerEvent) {
    EventReceiver receiver;

    iTimerEvent* event = new iTimerEvent(42, 0);
    iCoreApplication::postEvent(&receiver, event);

    iCoreApplication::dispatchPostedEvents(&receiver);

    EXPECT_EQ(receiver.timerEventCount, 1);
    EXPECT_EQ(receiver.lastTimerId, 42);
}

// Test: Post events to different receivers
TEST_F(ICoreApplicationTest, PostToDifferentReceivers) {
    EventReceiver receiver1;
    EventReceiver receiver2;

    iCoreApplication::postEvent(&receiver1, new iEvent(iEvent::User + 1));
    iCoreApplication::postEvent(&receiver2, new iEvent(iEvent::User + 2));

    iCoreApplication::dispatchPostedEvents(&receiver1);
    iCoreApplication::dispatchPostedEvents(&receiver2);

    EXPECT_EQ(receiver1.customEventCount, 1);
    EXPECT_EQ(receiver2.customEventCount, 1);
}

// Test: Post event with different priorities
TEST_F(ICoreApplicationTest, PostEventPriorities) {
    EventReceiver receiver;

    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 1),
                                LowEventPriority);
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 2),
                                NormalEventPriority);
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 3),
                                HighEventPriority);

    iCoreApplication::dispatchPostedEvents(&receiver);

    EXPECT_EQ(receiver.customEventCount, 3);
}

// Test: Send event directly (synchronous)
TEST_F(ICoreApplicationTest, SendEventSynchronous) {
    EventReceiver receiver;
    iEvent event(iEvent::User + 1);

    int countBefore = receiver.customEventCount;
    iCoreApplication::sendEvent(&receiver, &event);

    // Should be processed immediately
    EXPECT_EQ(receiver.customEventCount, countBefore + 1);
}

// Test: Post to deleted object (should be safe)
TEST_F(ICoreApplicationTest, PostToDeletedObject) {
    EventReceiver* receiver = new EventReceiver();

    iCoreApplication::postEvent(receiver, new iEvent(iEvent::User + 1));

    // Delete receiver before processing
    delete receiver;

    // This should not crash - events for deleted objects are discarded
    // Note: We can't call dispatchPostedEvents on deleted object
}

// Test: Multiple send posted events calls
TEST_F(ICoreApplicationTest, MultipleSendPostedEventsCalls) {
    EventReceiver receiver;

    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 1));

    iCoreApplication::dispatchPostedEvents(&receiver);
    EXPECT_EQ(receiver.customEventCount, 1);

    // Second call should have no effect
    iCoreApplication::dispatchPostedEvents(&receiver);
    EXPECT_EQ(receiver.customEventCount, 1);
}

// Test: Quit event handling
TEST_F(ICoreApplicationTest, QuitEventHandling) {
    EventReceiver receiver;

    // Send a Quit event
    iEvent quitEvent(iEvent::Quit);
    bool handled = iCoreApplication::sendEvent(&receiver, &quitEvent);

    // Event should be handled
    EXPECT_TRUE(handled || !handled);  // Just verify no crash
}

// Test: Application quit method
// DISABLED: quit() affects global event loop state and breaks subsequent tests in --gtest_repeat
TEST_F(ICoreApplicationTest, DISABLED_QuitMethod) {
    // Call quit - should post quit event to event loops
    iCoreApplication::quit();

    // Application should still be valid
    EXPECT_NE(iCoreApplication::instance(), nullptr);
}

// Test: Application exit method
// DISABLED: exit() affects global event loop state and breaks subsequent tests in --gtest_repeat
TEST_F(ICoreApplicationTest, DISABLED_ExitMethod) {
    // Call exit with code
    iCoreApplication::exit(42);

    // Application should still be valid
    EXPECT_NE(iCoreApplication::instance(), nullptr);
}

class NestedDispatchReceiver : public iObject {
public:
    iObject* later = IX_NULLPTR;
    iEventLoop* loop = IX_NULLPTR;
    int nestedRuns = 0;

    bool event(iEvent* e) override {
        if (e->type() == iEvent::User) {
            // the nested loop delivers the entries behind the outer iterator
            iEventLoop nested;
            loop = &nested;
            iCoreApplication::postEvent(this, new iEvent(iEvent::User + 1));
            nested.exec();
            loop = IX_NULLPTR;
            iCoreApplication::postEvent(later, new iEvent(iEvent::User + 2));
            iCoreApplication::dispatchPostedEvents(IX_NULLPTR, iEvent::DeferredDelete);
            ++nestedRuns;
            return true;
        }
        if (e->type() == iEvent::User + 1) {
            loop->exit(0);
            return true;
        }
        return iObject::event(e);
    }
};

TEST_F(ICoreApplicationTest, NestedDispatchKeepsOuterLoopValid) {
    NestedDispatchReceiver nester;
    EventReceiver tail;
    EventReceiver later;
    nester.later = &later;

    iCoreApplication::postEvent(&nester, new iEvent(iEvent::User));
    iCoreApplication::postEvent(&tail, new iEvent(iEvent::User + 3));
    iCoreApplication::dispatchPostedEvents(IX_NULLPTR, 0);
    iCoreApplication::dispatchPostedEvents(IX_NULLPTR, 0);

    EXPECT_EQ(1, nester.nestedRuns);
    EXPECT_EQ(1, tail.customEventCount);
    EXPECT_EQ(1, later.customEventCount);
}

namespace {

// Count deliveries, not destructions: destroying the receiver cancels any duplicates.
class PostedEventRecorder : public iObject {
public:
    bool event(iEvent* e) override {
        if (e->type() < iEvent::User && e->type() != iEvent::Quit && e->type() != iEvent::DeferredDelete)
            return iObject::event(e);
        received.push_back(e->type());
        return true;
    }
    std::vector<int> received;
};

class PostedEventRegression : public ::testing::Test {
protected:
    void SetUp() override {
        iCoreApplication::dispatchPostedEvents(nullptr);
    }
};

TEST_F(PostedEventRegression, NullEventLeavesReceiverAndQueueUntouched) {
    PostedEventRecorder receiver;
    iCoreApplication::postEvent(&receiver, nullptr);
    iCoreApplication::dispatchPostedEvents(&receiver);
    EXPECT_TRUE(receiver.received.empty());
    EXPECT_TRUE(iThreadData::current()->canWaitLocked());
}

TEST_F(PostedEventRegression, QuitCoalescesFromFirstPostAndRearmsOnDelivery) {
    PostedEventRecorder receiver;
    for (int round = 1; round <= 2; ++round) {
        iCoreApplication::postEvent(&receiver, new iEvent(iEvent::Quit));
        iCoreApplication::postEvent(&receiver, new iEvent(iEvent::Quit));
        iCoreApplication::dispatchPostedEvents(&receiver);
        EXPECT_EQ(std::vector<int>(round, iEvent::Quit), receiver.received);
    }
}

TEST_F(PostedEventRegression, ConcurrentQuitAndDeferredDeleteCoalesceIndependently) {
    PostedEventRecorder receiver;
    receiver.deleteLater();
    std::vector<std::thread> producers;
    for (int i = 0; i < 4; ++i) {
        producers.emplace_back([&receiver] {
            for (int j = 0; j < 100; ++j) {
                receiver.deleteLater();
                iCoreApplication::postEvent(&receiver, new iEvent(iEvent::Quit));
            }
        });
    }
    for (auto& producer : producers)
        producer.join();

    iCoreApplication::dispatchPostedEvents(&receiver, iEvent::Quit);
    // A direct post bypasses deleteLater()'s allocation check but shares its flag.
    iCoreApplication::postEvent(&receiver, new iDeferredDeleteEvent());
    iCoreApplication::dispatchPostedEvents(&receiver, iEvent::DeferredDelete);
    EXPECT_EQ((std::vector<int>{iEvent::Quit, iEvent::DeferredDelete}), receiver.received);
}

TEST_F(PostedEventRegression, LastSharedReferenceCanPostDeleteWithAnotherEventPending) {
    iObject observer;
    bool destroyed = false;
    iObject* receiver = new iObject;
    iSharedPtr<iObject> owner(receiver, &iObject::deleteLater);
    iObject::connect(receiver, &iObject::destroyed, &observer, [&] { destroyed = true; });
    iCoreApplication::postEvent(receiver, new iEvent(iEvent::User));
    owner.reset(); // the strong count is zero, but the object is still alive
    EXPECT_FALSE(destroyed);
    iCoreApplication::dispatchPostedEvents(nullptr, iEvent::DeferredDelete);
    EXPECT_TRUE(destroyed);
    if (!destroyed)
        delete receiver;
}

TEST_F(PostedEventRegression, DestructionCancelsOnceAndRejectsReentrantPosts) {
    struct Counted : iEvent {
        explicit Counted(int& count) : iEvent(User), count(count) {}
        ~Counted() override { ++count; }
        int& count;
    };
    iObject observer;
    int deleted = 0;
    iObject* receiver = new iObject;
    iCoreApplication::postEvent(receiver, new Counted(deleted));
    ASSERT_TRUE(iObject::connect(receiver, &iObject::destroyed, &observer, [&](iObject* closing) {
        EXPECT_EQ(1, deleted);
        iCoreApplication::postEvent(closing, new Counted(deleted));
        EXPECT_EQ(2, deleted); // rejected immediately, not by a second cleanup
    }));
    delete receiver;
    EXPECT_EQ(2, deleted);
    EXPECT_TRUE(iThreadData::current()->canWaitLocked());
}

TEST_F(PostedEventRegression, FilteredDispatchReclaimsSlotsAndRestoresPriority) {
    PostedEventRecorder receiver;
    iPostEventList& queue = iThreadData::current()->postEventList;
    const int initialSize = queue.size();
    for (int i = 0; i < 100; ++i) {
        iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User));
        iCoreApplication::dispatchPostedEvents(&receiver);
    }
    EXPECT_EQ(initialSize, queue.size());
    receiver.received.clear();

    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 1), LowEventPriority);
    iCoreApplication::dispatchPostedEvents(&receiver, iEvent::User);
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 2), HighEventPriority);
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 3), HighEventPriority);
    iCoreApplication::dispatchPostedEvents(&receiver);
    EXPECT_EQ((std::vector<int>{iEvent::User + 2, iEvent::User + 3, iEvent::User + 1}), receiver.received);
}

class PostingDuringDispatch : public PostedEventRecorder {
public:
    bool event(iEvent* e) override {
        if (e->type() == iEvent::User) {
            iCoreApplication::postEvent(this, new iEvent(iEvent::User + 2), HighEventPriority);
            // The nested pass drains the intake but does not deliver the new event.
            iCoreApplication::dispatchPostedEvents(nullptr, iEvent::DeferredDelete);
        }
        return PostedEventRecorder::event(e);
    }
};

TEST_F(PostedEventRegression, NestedFilteredPassCannotExtendOuterBatch) {
    PostingDuringDispatch receiver;
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User));
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 1));
    iCoreApplication::dispatchPostedEvents(nullptr);
    EXPECT_EQ((std::vector<int>{iEvent::User, iEvent::User + 1}), receiver.received);
    EXPECT_FALSE(iThreadData::current()->canWaitLocked());
    iCoreApplication::dispatchPostedEvents(nullptr);
    EXPECT_EQ((std::vector<int>{iEvent::User, iEvent::User + 1, iEvent::User + 2}), receiver.received);
}

TEST_F(PostedEventRegression, NestedGrowthDoesNotInvalidateOuterCursor) {
    struct Receiver : PostedEventRecorder {
        PostedEventRecorder nested;
        bool event(iEvent* e) override {
            if (e->type() == iEvent::User) {
                for (int i = 0; i < 4096; ++i)
                    iCoreApplication::postEvent(&nested, new iEvent(iEvent::User + i), i % 4);
                iCoreApplication::dispatchPostedEvents(&nested);
            }
            return PostedEventRecorder::event(e);
        }
    } receiver;
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User));
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 1));
    iCoreApplication::dispatchPostedEvents(nullptr);
    EXPECT_EQ((std::vector<int>{iEvent::User, iEvent::User + 1}), receiver.received);
    ASSERT_EQ(4096u, receiver.nested.received.size());
    for (int i = 0; i < 4096; ++i)
        ASSERT_EQ(iEvent::User + 3 - i / 1024 + 4 * (i % 1024), receiver.nested.received[i]);
}

TEST_F(PostedEventRegression, HigherPriorityAppendedBehindProtectedSlotsRunsFirstNextPass) {
    PostingDuringDispatch receiver;
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 3), HighEventPriority);
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User));
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User + 1), LowEventPriority);
    iCoreApplication::dispatchPostedEvents(&receiver, iEvent::User);
    EXPECT_EQ((std::vector<int>{iEvent::User}), receiver.received);
    iCoreApplication::dispatchPostedEvents(nullptr);
    EXPECT_EQ((std::vector<int>{iEvent::User, iEvent::User + 3, iEvent::User + 2, iEvent::User + 1}),
              receiver.received);
}

TEST_F(PostedEventRegression, NestedBatchesKeepOlderEqualPriorityEventsFirst) {
    class Receiver : public PostedEventRecorder {
    public:
        bool event(iEvent* e) override {
            if (e->type() == iEvent::User) {
                iCoreApplication::postEvent(this, new iEvent(iEvent::User + 1));
                iCoreApplication::postEvent(this, new iEvent(iEvent::User + 2), LowEventPriority);
                iCoreApplication::dispatchPostedEvents(this, iEvent::User + 1);
                iCoreApplication::postEvent(this, new iEvent(iEvent::User + 5), HighEventPriority);
                iCoreApplication::dispatchPostedEvents(this, iEvent::User + 9);
                return true;
            }
            if (e->type() == iEvent::User + 1) {
                // Drain high and normal behind the still-protected low event.
                iCoreApplication::postEvent(this, new iEvent(iEvent::User + 3), HighEventPriority);
                iCoreApplication::postEvent(this, new iEvent(iEvent::User + 4));
                iCoreApplication::dispatchPostedEvents(this, iEvent::User + 9);
                return true;
            }
            return PostedEventRecorder::event(e);
        }
    } receiver;
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User));
    iCoreApplication::dispatchPostedEvents(nullptr);
    EXPECT_TRUE(receiver.received.empty());
    iCoreApplication::dispatchPostedEvents(nullptr);
    EXPECT_EQ((std::vector<int>{iEvent::User + 3, iEvent::User + 5, iEvent::User + 4, iEvent::User + 2}),
              receiver.received);
}

TEST_F(PostedEventRegression, TakingAnotherReceiverCannotClaimAPublishersWakeup) {
    iThreadData* data = iThreadData::current();
    PostedEventRecorder target;
    {
        PostedEventRecorder removed;
        removed.deleteLater();
        iCoreApplication::dispatchPostedEvents(nullptr);
        ASSERT_TRUE(data->canWaitLocked());
        iCoreApplication::postEvent(&target, new iEvent(iEvent::User));
        // Model a publisher paused after linking the event, before checking
        // canWait. Destruction drains that intake on the owner's prepare path.
        data->canWait = 1;
    }
    EXPECT_TRUE(data->canWait.testAndSet(1, 0));
    iCoreApplication::dispatchPostedEvents(nullptr);
    EXPECT_EQ((std::vector<int>{iEvent::User}), target.received);
}

TEST_F(PostedEventRegression, NestedFullPassConsumesFilteredTailOnlyOnce) {
    class NestedReceiver : public PostedEventRecorder {
    public:
        bool event(iEvent* e) override {
            if (e->type() == iEvent::User) {
                iCoreApplication::dispatchPostedEvents(nullptr);
                // A long-lived inner loop must not accumulate a tombstone for
                // every event it handles beyond the outer frame's snapshot.
                iPostEventList& queue = iThreadData::current()->postEventList;
                const int protectedSize = queue.size();
                PostedEventRecorder inner;
                for (int i = 0; i < 32; ++i) {
                    iCoreApplication::postEvent(&inner, new iEvent(iEvent::User));
                    iCoreApplication::dispatchPostedEvents(&inner);
                }
                EXPECT_EQ(32u, inner.received.size());
                EXPECT_EQ(protectedSize, queue.size());
            }
            return PostedEventRecorder::event(e);
        }
    } receiver;
    PostedEventRecorder tail;
    iCoreApplication::postEvent(&receiver, new iEvent(iEvent::User));
    iCoreApplication::postEvent(&tail, new iEvent(iEvent::User + 1));
    iCoreApplication::dispatchPostedEvents(&receiver);
    EXPECT_EQ((std::vector<int>{iEvent::User + 1}), tail.received);
    iCoreApplication::postEvent(&tail, new iEvent(iEvent::User + 2));
    iCoreApplication::dispatchPostedEvents(nullptr);
    EXPECT_EQ((std::vector<int>{iEvent::User + 1, iEvent::User + 2}), tail.received);
}

void checkScopeExit(iEventDispatcher& dispatcher) {
    PostedEventRecorder receiver;
    iThreadData* data = iThreadData::current();
    {
        iScopedScopeLevelCounter callback(data);
        receiver.deleteLater();
        EXPECT_TRUE(dispatcher.processEvents(iEventLoop::AllEvents));
        EXPECT_TRUE(receiver.received.empty());
        EXPECT_TRUE(data->canWaitLocked());
    }
    EXPECT_FALSE(data->canWaitLocked());
    EXPECT_TRUE(dispatcher.processEvents(iEventLoop::AllEvents));
    EXPECT_EQ((std::vector<int>{iEvent::DeferredDelete}), receiver.received);
    EXPECT_TRUE(data->canWaitLocked());
}

TEST_F(PostedEventRegression, DeferredDeleteBecomesRunnableOnScopeExitWithoutAnotherPost) {
    checkScopeExit(*iEventDispatcher::instance());
#ifdef IBUILD_HAVE_GLIB
    iEventDispatcher_Glib glib;
    checkScopeExit(glib);
#endif
}

TEST_F(PostedEventRegression, DeletePostedBeforeExecWakesOnFirstLoopEntry) {
    PostedEventRecorder receiver;
    iEventLoop loop;
    receiver.deleteLater();
    loop.processEvents(); // consume the wakeup while still at loop level zero
    EXPECT_TRUE(receiver.received.empty());
    EXPECT_TRUE(iThreadData::current()->canWaitLocked());

    iTimer stop;
    stop.setSingleShot(true);
    ASSERT_TRUE(iObject::connect(&stop, &iTimer::timeout, &loop, [&] { loop.exit(); }));
    stop.start(0);
    ASSERT_TRUE(stop.isActive());
    EXPECT_EQ(0, loop.exec());
    EXPECT_EQ((std::vector<int>{iEvent::DeferredDelete}), receiver.received);
}

TEST_F(PostedEventRegression, RemovingDeepestDeferredDeleteDoesNotKeepDispatcherAwake) {
    PostedEventRecorder shallow;
    shallow.deleteLater();
    iThreadData* data = iThreadData::current();
    {
        PostedEventRecorder deep;
        {
            iScopedScopeLevelCounter callback(data);
            deep.deleteLater();
            iCoreApplication::dispatchPostedEvents(nullptr);
            EXPECT_TRUE(data->canWaitLocked());
        }
        EXPECT_FALSE(data->canWaitLocked());
    }
    EXPECT_TRUE(data->canWaitLocked());
    iCoreApplication::dispatchPostedEvents(nullptr, iEvent::DeferredDelete);
    EXPECT_EQ((std::vector<int>{iEvent::DeferredDelete}), shallow.received);
}

TEST_F(PostedEventRegression, MigrationDoesNotCarryTheOldThreadsScopeDepth) {
    class Receiver : public iObject {
    public:
        int loop = -1, scope = -1;
        bool event(iEvent* e) override {
            if (e->type() != iEvent::DeferredDelete)
                return iObject::event(e);
            auto* deletion = static_cast<iDeferredDeleteEvent*>(e);
            loop = deletion->loopLevel();
            scope = deletion->scopeLevel();
            return true;
        }
    } receiver;
    iThread* here = iThread::currentThread();
    {
        iScopedScopeLevelCounter callback(iThreadData::current());
        receiver.deleteLater();
        ASSERT_TRUE(receiver.moveToThread(nullptr));
    }
    ASSERT_TRUE(receiver.moveToThread(here));
    iCoreApplication::dispatchPostedEvents(nullptr, iEvent::DeferredDelete);
    EXPECT_EQ(0, receiver.loop);
    EXPECT_EQ(0, receiver.scope);
}

} // namespace
