/**
 * @file test_ipoll.cpp
 * @brief Unit tests for iPoller
 */

#include <gtest/gtest.h>
#include <core/kernel/ipoll.h>

#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace iShell;

extern bool g_testKernel;

namespace {

struct ReadyRecord {
    iPollFD* fd;
    void* userdata;
    short revents;
};

void recordReady(iPollFD* fd, void* userdata, void* context)
{
    std::vector<ReadyRecord>* list = static_cast<std::vector<ReadyRecord>*>(context);
    ReadyRecord record = { fd, userdata, fd->pfd.revents };
    list->push_back(record);
}

class PollerTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!g_testKernel) {
            GTEST_SKIP() << "Kernel module tests are disabled";
        }
        ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, m_pair));
        m_watched.pfd.fd = m_pair[0];
        m_watched.pfd.events = IX_IO_IN;
    }

    void TearDown() override {
        if (m_pair[0] >= 0) ::close(m_pair[0]);
        if (m_pair[1] >= 0) ::close(m_pair[1]);
    }

    std::vector<ReadyRecord> waitNow() {
        std::vector<ReadyRecord> ready;
        EXPECT_GE(m_poller.wait(0, recordReady, &ready), 0);
        return ready;
    }

    void makeReadable() {
        const char byte = 'x';
        ASSERT_EQ(1, ::write(m_pair[1], &byte, 1));
    }

    void drain() {
        char buffer[16];
        while (::recv(m_pair[0], buffer, sizeof(buffer), MSG_DONTWAIT) > 0) {}
    }

    int m_pair[2] = { -1, -1 };
    iPoller m_poller;
    iPollFD m_watched;
    int m_owner = 0;
};

} // namespace

TEST_F(PollerTest, WaitHandsBackTheRegisteredUserdata) {
    ASSERT_EQ(0, m_poller.addFd(&m_watched, &m_owner));
    EXPECT_TRUE(waitNow().empty());

    makeReadable();
    const std::vector<ReadyRecord> ready = waitNow();
    ASSERT_EQ(1u, ready.size());
    EXPECT_EQ(&m_watched, ready[0].fd);
    EXPECT_EQ(&m_owner, ready[0].userdata);
    EXPECT_TRUE(ready[0].revents & IX_IO_IN);
}

TEST_F(PollerTest, ReadAndWriteOnOneFdAreReportedOnce) {
    m_watched.pfd.events = IX_IO_IN | IX_IO_OUT;
    ASSERT_EQ(0, m_poller.addFd(&m_watched, &m_owner));
    makeReadable();

    const std::vector<ReadyRecord> ready = waitNow();
    ASSERT_EQ(1u, ready.size());
    EXPECT_EQ(IX_IO_IN | IX_IO_OUT, ready[0].revents & (IX_IO_IN | IX_IO_OUT));
}

TEST_F(PollerTest, IdleOrRemovedFdReadsNoEvents) {
    ASSERT_EQ(0, m_poller.addFd(&m_watched, &m_owner));
    makeReadable();
    ASSERT_EQ(1u, waitNow().size());

    drain();
    EXPECT_TRUE(waitNow().empty());
    EXPECT_EQ(0, m_watched.pfd.revents);

    makeReadable();
    ASSERT_EQ(1u, waitNow().size());
    ASSERT_EQ(0, m_poller.removeFd(&m_watched, &m_owner));
    EXPECT_EQ(0, m_watched.pfd.revents);
    EXPECT_TRUE(waitNow().empty());
}

TEST_F(PollerTest, OnlyTheRegisteredOwnerMayChangeAnFd) {
    int other = 0;
    ASSERT_EQ(0, m_poller.addFd(&m_watched, &m_owner));
    EXPECT_EQ(-1, m_poller.addFd(&m_watched, &other));
    EXPECT_EQ(-1, m_poller.updateFd(&m_watched, &other));
    EXPECT_EQ(-1, m_poller.removeFd(&m_watched, &other));

    makeReadable();
    const std::vector<ReadyRecord> ready = waitNow();
    ASSERT_EQ(1u, ready.size());
    EXPECT_EQ(&m_owner, ready[0].userdata);

    ASSERT_EQ(0, m_poller.removeFd(&m_watched, &m_owner));
    EXPECT_EQ(0, m_poller.addFd(&m_watched, &other));
}

TEST_F(PollerTest, NullUserdataCanEnableWriteViaUpdateFd) {
    m_watched.pfd.events = IX_IO_IN;
    ASSERT_EQ(0, m_poller.addFd(&m_watched, nullptr));
    EXPECT_TRUE(waitNow().empty());

    m_watched.pfd.events = IX_IO_IN | IX_IO_OUT;
    ASSERT_EQ(0, m_poller.updateFd(&m_watched, nullptr));
    makeReadable();

    const std::vector<ReadyRecord> ready = waitNow();
    ASSERT_EQ(1u, ready.size());
    EXPECT_EQ(&m_watched, ready[0].fd);
    EXPECT_EQ(nullptr, ready[0].userdata);
    EXPECT_EQ(IX_IO_IN | IX_IO_OUT, ready[0].revents & (IX_IO_IN | IX_IO_OUT));
    ASSERT_EQ(0, m_poller.removeFd(&m_watched, nullptr));

    // Removing a null-userdata fd must prevent updateFd/removeFd from re-arming it.
    EXPECT_EQ(-1, m_poller.removeFd(&m_watched, nullptr));
    EXPECT_EQ(-1, m_poller.updateFd(&m_watched, nullptr));
    EXPECT_TRUE(waitNow().empty());
}

TEST_F(PollerTest, NonBlockingWaitStillReportsReadyFdAfterChangelistError) {
    ASSERT_EQ(0, m_poller.addFd(&m_watched, &m_owner));

    int extraPair[2] = { -1, -1 };
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, extraPair));
    iPollFD extra;
    extra.pfd.fd = extraPair[0];
    extra.pfd.events = IX_IO_IN;
    ASSERT_EQ(0, m_poller.addFd(&extra, nullptr));
    EXPECT_TRUE(waitNow().empty());

    // On kqueue, extra has no EVFILT_WRITE yet; updating it without IX_IO_OUT
    // queues EV_DISABLE on that absent filter (EV_ERROR / ENOENT). A non-blocking
    // wait must still scan and report m_watched instead of stopping at the receipt.
    makeReadable();
    ASSERT_EQ(0, m_poller.updateFd(&extra, nullptr));

    const std::vector<ReadyRecord> ready = waitNow();
    ASSERT_EQ(1u, ready.size());
    EXPECT_EQ(&m_watched, ready[0].fd);
    EXPECT_EQ(&m_owner, ready[0].userdata);
    EXPECT_TRUE(ready[0].revents & IX_IO_IN);

    EXPECT_EQ(0, m_poller.removeFd(&extra, nullptr));
    EXPECT_EQ(0, m_poller.removeFd(&m_watched, &m_owner));
    ::close(extraPair[0]);
    ::close(extraPair[1]);
}

TEST_F(PollerTest, RemovingFdPreservesLaterQueuedRegistration) {
    int extraPair[2];
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, extraPair));
    iPollFD extra;
    extra.pfd.fd = extraPair[0];
    extra.pfd.events = IX_IO_IN;
    EXPECT_EQ(0, m_poller.addFd(&extra, nullptr));
    EXPECT_TRUE(waitNow().empty());

    // On kqueue the update disables a write filter that was never added.
    // Removing extra must still apply the valid registration queued after it.
    EXPECT_EQ(0, m_poller.updateFd(&extra, nullptr));
    EXPECT_EQ(0, m_poller.addFd(&m_watched, &m_owner));
    EXPECT_EQ(0, m_poller.removeFd(&extra, nullptr));
    ::close(extraPair[0]);
    ::close(extraPair[1]);

    makeReadable();
    const std::vector<ReadyRecord> ready = waitNow();
    EXPECT_EQ(0, m_poller.removeFd(&m_watched, &m_owner));
    ASSERT_EQ(1u, ready.size());
    EXPECT_EQ(&m_watched, ready[0].fd);
    EXPECT_TRUE(ready[0].revents & IX_IO_IN);
}

TEST_F(PollerTest, DisabledFdDoesNotWakeForHangup) {
    ASSERT_EQ(0, m_poller.addFd(&m_watched, &m_owner));
    ASSERT_EQ(0, m_poller.disableFd(&m_watched));
    ASSERT_EQ(0, ::close(m_pair[1]));
    m_pair[1] = -1;
    EXPECT_TRUE(waitNow().empty());

    ASSERT_EQ(0, m_poller.enableFd(&m_watched));
    const std::vector<ReadyRecord> ready = waitNow();
    EXPECT_EQ(0, m_poller.removeFd(&m_watched, &m_owner));
    ASSERT_EQ(1u, ready.size());
    EXPECT_EQ(&m_owner, ready[0].userdata);
    EXPECT_TRUE(ready[0].revents & IX_IO_HUP);
}
