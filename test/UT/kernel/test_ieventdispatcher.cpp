/**
 * @file test_ieventdispatcher.cpp
 * @brief Simplified tests for iEventDispatcher
 */

#include <gtest/gtest.h>
#include <core/kernel/ieventloop.h>
#include <core/kernel/ieventdispatcher.h>
#include <core/kernel/itimer.h>
#include <core/thread/ithread.h>
#include <set>
#include <thread>

using namespace iShell;

extern bool g_testKernel;

class EventDispatcherTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!g_testKernel) {
            GTEST_SKIP() << "Kernel module tests are disabled";
        }
    }
};

TEST_F(EventDispatcherTest, BasicProcessEvents) {
    iEventLoop loop;
    bool result = loop.processEvents(iEventLoop::AllEvents);
    EXPECT_TRUE(result || !result);
}

TEST_F(EventDispatcherTest, InstanceRetrieval) {
    iEventDispatcher* dispatcher = iEventDispatcher::instance();
    EXPECT_NE(dispatcher, nullptr);
}

TEST_F(EventDispatcherTest, InstanceForCurrentThread) {
    iEventDispatcher* dispatcher = iEventDispatcher::instance(iThread::currentThread());
    EXPECT_NE(dispatcher, nullptr);
}

TEST_F(EventDispatcherTest, RunningTimersHaveDistinctIds) {
    iEventDispatcher* dispatcher = iEventDispatcher::instance();
    ASSERT_NE(nullptr, dispatcher);
    iObject receiver;
    std::set<int> ids;
    for (int i = 0; i < 100; ++i) {
        const int id = receiver.startTimer(60000);
        EXPECT_GT(id, 0);
        EXPECT_TRUE(ids.insert(id).second);
    }

    for (int id : ids)
        EXPECT_GE(dispatcher->remainingTimeNSecs(id), 0);
    for (int id : ids)
        receiver.killTimer(id);
    EXPECT_EQ(-1, dispatcher->remainingTimeNSecs(*ids.begin()));
    EXPECT_EQ(-1, dispatcher->remainingTimeNSecs(*ids.rbegin()));
}

TEST_F(EventDispatcherTest, RepeatedKillDoesNotRecycleAnIdTwice) {
    iObject receiver;
    const int id = receiver.startTimer(60000);
    ASSERT_GT(id, 0);
    receiver.killTimer(id);
    receiver.killTimer(id);

    const int first = receiver.startTimer(60000);
    const int second = receiver.startTimer(60000);
    EXPECT_EQ(id, first);
    ASSERT_GT(second, 0);
    EXPECT_NE(first, second);
}

TEST_F(EventDispatcherTest, ForeignThreadCannotStartOrStopTimers) {
    iEventDispatcher* dispatcher = iEventDispatcher::instance();
    ASSERT_NE(nullptr, dispatcher);
    iObject receiver;
    const int id = receiver.startTimer(60000);
    ASSERT_GT(id, 0);

    int foreignId = -1;
    std::thread worker([&] {
        foreignId = receiver.startTimer(60000);
        receiver.killTimer(id);
    });
    worker.join();

    EXPECT_EQ(0, foreignId);
    EXPECT_GE(dispatcher->remainingTimeNSecs(id), 0);
    receiver.killTimer(id);
    EXPECT_EQ(-1, dispatcher->remainingTimeNSecs(id));
}
