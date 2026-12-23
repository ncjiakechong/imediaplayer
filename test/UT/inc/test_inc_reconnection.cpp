/**
 * @file test_inc_reconnection.cpp
 * @brief Unit tests for INC reconnection logic
 */

#include <cstring>
#include <vector>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>
#include <core/inc/iincserver.h>
#include <core/inc/iinccontext.h>
#include <core/inc/iincoperation.h>
#include <core/inc/iincstream.h>
#include <core/inc/iincerror.h>
#include <core/kernel/icoreapplication.h>
#include <core/thread/ithread.h>
#include <core/thread/imutex.h>
#include <core/thread/icondition.h>
#include <core/kernel/ieventloop.h>
#include <core/kernel/ieventdispatcher.h>
#include <core/utils/idatetime.h>

using namespace iShell;

// Simple echo server for testing
class TestEchoServer : public iINCServer
{
    IX_OBJECT(TestEchoServer)
public:
    TestEchoServer(iObject* parent = IX_NULLPTR)
        : iINCServer(iString("TestEchoServer"), parent)
    {
    }

protected:
    void handleMethod(iINCConnection* conn, xuint32 seqNum, const iString& method,
                     xuint16 version, const iByteArray& args) override
    {
        // Echo back
        sendMethodReply(conn, seqNum, INC_OK, args);
    }

    void handleBinaryData(iINCConnection* conn, xuint32 channelId,
                          xuint32 seqNum, bool broadcast, xint64 pos,
                          const iByteArray& data) override
    {
        IX_UNUSED(conn);
        IX_UNUSED(channelId);
        IX_UNUSED(seqNum);
        IX_UNUSED(broadcast);
        IX_UNUSED(pos);
        IX_UNUSED(data);
    }
};

class ReconnectionHelper : public iObject
{
    IX_OBJECT(ReconnectionHelper)
public:
    bool connected = false;
    bool disconnected = false;
    bool failed = false;
    bool connecting = false;
    bool streamAttached = false;
    bool streamDetached = false;
    bool streamAttaching = false;
    int disconnects = 0;
    std::vector<iINCStream::State> streamStates;
    iMutex mutex;
    iCondition condition;

    void onStateChanged(iINCContext::State prev, iINCContext::State curr)
    {
        iScopedLock<iMutex> lock(mutex);
        printf("ReconnectionHelper::onStateChanged: %d -> %d\n", prev, curr);
        connected = (curr == iINCContext::STATE_CONNECTED);
        disconnected = (curr == iINCContext::STATE_TERMINATED || curr == iINCContext::STATE_FAILED || curr == iINCContext::STATE_READY);
        failed = (curr == iINCContext::STATE_FAILED);
        connecting = (curr == iINCContext::STATE_CONNECTING);
        condition.broadcast();
    }

    void onStreamStateChanged(iINCStream::State prev, iINCStream::State curr)
    {
        iScopedLock<iMutex> lock(mutex);
        printf("ReconnectionHelper::onStreamStateChanged: %d -> %d\n", prev, curr);
        streamAttached = (curr == iINCStream::STATE_ATTACHED);
        streamDetached = (curr == iINCStream::STATE_DETACHED);
        streamAttaching = (curr == iINCStream::STATE_ATTACHING);
        streamStates.push_back(curr);
        condition.broadcast();
    }

    void onDisconnected()
    {
        iScopedLock<iMutex> lock(mutex);
        ++disconnects;
        condition.broadcast();
    }
};

/// A port whose connections wait unanswered in the listen backlog, so every attempt ends at the connect timeout
class SilentListener
{
public:
    explicit SilentListener(xuint16 port) : m_fd(::socket(AF_INET, SOCK_STREAM, 0)), m_listening(false)
    {
        int one = 1;
        ::setsockopt(m_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        m_listening = (m_fd >= 0) && (0 == ::bind(m_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)))
                      && (0 == ::listen(m_fd, 16));
    }
    ~SilentListener() { if (m_fd >= 0) ::close(m_fd); }

    bool listening() const { return m_listening; }

private:
    int m_fd;
    bool m_listening;
};

class INCReconnectionTest : public ::testing::Test
{
protected:
    void SetUp() override {
        if (!iCoreApplication::instance()) {
            static int argc = 1;
            static char* argv[] = {(char*)"test"};
            app = new iCoreApplication(argc, argv);
        }
        iEventDispatcher::instance();
    }

    void waitForState(ReconnectionHelper* helper, iINCContext::State state, int timeoutMs) {
        iEventLoop loop;
        iTime timer;
        timer.start();
        while (true) {
            {
                iScopedLock<iMutex> lock(helper->mutex);
                if (state == iINCContext::STATE_CONNECTED && helper->connected) break;
                if (state == iINCContext::STATE_FAILED && helper->failed) break;
                if (state == iINCContext::STATE_CONNECTING && helper->connecting) break;
                if (state == iINCContext::STATE_TERMINATED && helper->disconnected) break;
            }
            if (timer.elapsed() > timeoutMs) break;
            loop.processEvents();
            iThread::msleep(10);
        }
    }

    void waitForStreamState(ReconnectionHelper* helper, iINCStream::State state, int timeoutMs) {
        iEventLoop loop;
        iTime timer;
        timer.start();
        while (true) {
            {
                iScopedLock<iMutex> lock(helper->mutex);
                if (state == iINCStream::STATE_ATTACHED && helper->streamAttached) break;
                if (state == iINCStream::STATE_DETACHED && helper->streamDetached) break;
                if (state == iINCStream::STATE_ATTACHING && helper->streamAttaching) break;
            }
            if (timer.elapsed() > timeoutMs) break;
            loop.processEvents();
            iThread::msleep(10);
        }
    }

    iCoreApplication* app = nullptr;
};

TEST_F(INCReconnectionTest, ContextReconnection)
{
    // 1. Start Server
    TestEchoServer* server = new TestEchoServer();
    iINCServerConfig config;
    server->setConfig(config);
    ASSERT_EQ(server->listenOn(iString("tcp://127.0.0.1:9092")), 0);

    // 2. Connect Client
    iINCContext* context = new iINCContext(iString("TestClient"));
    iINCContextConfig ctxConfig;
    ctxConfig.setAutoReconnect(true);
    ctxConfig.setReconnectIntervalMs(500);
    // Bound the backoff so the restarted server is found again quickly
    ctxConfig.setMaxReconnectIntervalMs(1000);
    ctxConfig.setMaxReconnectAttempts(20);
    context->setConfig(ctxConfig);

    ReconnectionHelper* helper = new ReconnectionHelper();
    
    iObject::connect(context, &iINCContext::stateChanged, helper, &ReconnectionHelper::onStateChanged);
    context->connectTo(iString("tcp://127.0.0.1:9092"));

    // Wait for connection
    waitForState(helper, iINCContext::STATE_CONNECTED, 5000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->connected);
    }

    // 3. Stop Server (Simulate failure)
    server->close();
    delete server;
    server = nullptr;

    // Wait for disconnect (masked as CONNECTING)
    waitForState(helper, iINCContext::STATE_CONNECTING, 2000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->connecting);
    }

    // Give some time for cleanup
    iThread::msleep(100);

    // 4. Restart Server
    server = new TestEchoServer();
    server->setConfig(config);
    ASSERT_EQ(server->listenOn(iString("tcp://127.0.0.1:9092")), 0);

    // 5. Wait for Reconnection
    // iINCContext should automatically reconnect
    waitForState(helper, iINCContext::STATE_CONNECTED, 10000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->connected);
    }

    delete context;
    delete helper;
    if (server) delete server;
}

TEST_F(INCReconnectionTest, StreamReconnection)
{
    // 1. Start Server
    TestEchoServer* server = new TestEchoServer();
    iINCServerConfig config;
    server->setConfig(config);
    ASSERT_EQ(server->listenOn(iString("tcp://127.0.0.1:9093")), 0);

    // 2. Connect Client
    iINCContext* context = new iINCContext(iString("TestClient"));
    iINCContextConfig ctxConfig;
    ctxConfig.setAutoReconnect(true);
    ctxConfig.setReconnectIntervalMs(500);
    // Bound the backoff so the restarted server is found again quickly
    ctxConfig.setMaxReconnectIntervalMs(1000);
    ctxConfig.setMaxReconnectAttempts(20);
    context->setConfig(ctxConfig);

    ReconnectionHelper* helper = new ReconnectionHelper();
    
    iObject::connect(context, &iINCContext::stateChanged, helper, &ReconnectionHelper::onStateChanged);
    context->connectTo(iString("tcp://127.0.0.1:9093"));

    // Wait for connection
    waitForState(helper, iINCContext::STATE_CONNECTED, 2000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->connected);
    }

    // 3. Create Stream
    iINCStream* stream = new iINCStream(iString("TestStream"), context);
    iObject::connect(stream, &iINCStream::stateChanged, helper, &ReconnectionHelper::onStreamStateChanged);

    bool attached = stream->attach(iINCChannel::MODE_WRITE);
    EXPECT_TRUE(attached);

    // Wait for initial attachment
    waitForStreamState(helper, iINCStream::STATE_ATTACHED, 2000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->streamAttached);
    }

    // 4. Stop Server
    server->close();
    delete server;
    server = nullptr;

    // Wait for disconnect (masked as CONNECTING)
    waitForState(helper, iINCContext::STATE_CONNECTING, 2000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->connecting);
    }

    // Wait for stream detach (masked as ATTACHING)
    waitForStreamState(helper, iINCStream::STATE_ATTACHING, 2000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->streamAttaching);
    }

    // Give some time for cleanup
    iThread::msleep(2000);

    // 5. Restart Server
    server = new TestEchoServer();
    server->setConfig(config);
    ASSERT_EQ(server->listenOn(iString("tcp://127.0.0.1:9093")), 0);

    // Wait for server to be ready
    iThread::msleep(500);

    // 6. Wait for Reconnection
    waitForState(helper, iINCContext::STATE_CONNECTED, 10000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->connected);
    }

    // 7. Wait for Stream Auto-Reattach
    // iINCStream should automatically re-attach when context reconnects
    waitForStreamState(helper, iINCStream::STATE_ATTACHED, 5000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->streamAttached);
    }

    delete stream;
    delete context;
    delete helper;
    if (server) delete server;
}

TEST_F(INCReconnectionTest, StreamReconnectionFailure)
{
    // 1. Start Server
    TestEchoServer* server = new TestEchoServer();
    iINCServerConfig config;
    server->setConfig(config);
    ASSERT_EQ(server->listenOn(iString("tcp://127.0.0.1:9094")), 0);

    // 2. Connect Client with limited retries
    iINCContext* context = new iINCContext(iString("TestClient"));
    iINCContextConfig ctxConfig;
    ctxConfig.setAutoReconnect(true);
    ctxConfig.setReconnectIntervalMs(100);
    ctxConfig.setMaxReconnectAttempts(2); // Only 2 retries
    context->setConfig(ctxConfig);

    ReconnectionHelper* helper = new ReconnectionHelper();
    
    iObject::connect(context, &iINCContext::stateChanged, helper, &ReconnectionHelper::onStateChanged);
    context->connectTo(iString("tcp://127.0.0.1:9094"));

    // Wait for connection
    waitForState(helper, iINCContext::STATE_CONNECTED, 2000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->connected);
    }

    // 3. Create Stream
    iINCStream* stream = new iINCStream(iString("TestStream"), context);
    iObject::connect(stream, &iINCStream::stateChanged, helper, &ReconnectionHelper::onStreamStateChanged);

    bool attached = stream->attach(iINCChannel::MODE_WRITE);
    EXPECT_TRUE(attached);

    // Wait for initial attachment
    waitForStreamState(helper, iINCStream::STATE_ATTACHED, 2000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->streamAttached);
    }

    // 4. Stop Server
    server->close();
    delete server;
    server = nullptr;

    // Wait for disconnect (masked as CONNECTING)
    waitForState(helper, iINCContext::STATE_CONNECTING, 2000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->connecting);
    }

    // Wait for stream detach (masked as ATTACHING)
    waitForStreamState(helper, iINCStream::STATE_ATTACHING, 2000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->streamAttaching);
    }

    // 5. Wait for Reconnection Failure (should exhaust retries)
    // 2 retries * 100ms + overhead -> wait 2 seconds
    waitForState(helper, iINCContext::STATE_FAILED, 5000);

    {
        iScopedLock<iMutex> lock(helper->mutex);
        // Context should be in FAILED state (which is disconnected)
        EXPECT_TRUE(helper->failed);
        // Stream should still be DETACHED
        EXPECT_TRUE(helper->streamDetached);
    }

    delete stream;
    delete context;
    delete helper;
}

TEST_F(INCReconnectionTest, StreamDetachReportsDetaching)
{
    TestEchoServer* server = new TestEchoServer();
    ASSERT_EQ(server->listenOn(iString("tcp://127.0.0.1:9095")), 0);

    iINCContext* context = new iINCContext(iString("TestClient"));
    ReconnectionHelper* helper = new ReconnectionHelper();
    iObject::connect(context, &iINCContext::stateChanged, helper, &ReconnectionHelper::onStateChanged);
    context->connectTo(iString("tcp://127.0.0.1:9095"));
    waitForState(helper, iINCContext::STATE_CONNECTED, 2000);

    iINCStream* stream = new iINCStream(iString("TestStream"), context);
    iObject::connect(stream, &iINCStream::stateChanged, helper, &ReconnectionHelper::onStreamStateChanged);
    EXPECT_TRUE(stream->attach(iINCChannel::MODE_WRITE));
    waitForStreamState(helper, iINCStream::STATE_ATTACHED, 2000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->streamAttached);
        helper->streamStates.clear();
    }

    // Until the server confirms the release; a stream the user detaches is no channel to reattach
    stream->detach();
    EXPECT_EQ(iINCStream::STATE_DETACHING, stream->state());
    waitForStreamState(helper, iINCStream::STATE_DETACHED, 2000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_EQ((std::vector<iINCStream::State>{iINCStream::STATE_DETACHING, iINCStream::STATE_DETACHED}),
                  helper->streamStates);
    }

    delete stream;
    delete context;
    delete helper;
    delete server;
}

TEST_F(INCReconnectionTest, StreamDetachWhileAttachingReportsDetached)
{
    TestEchoServer* server = new TestEchoServer();
    ASSERT_EQ(server->listenOn(iString("tcp://127.0.0.1:9098")), 0);

    iINCContext* context = new iINCContext(iString("TestClient"));
    ReconnectionHelper* helper = new ReconnectionHelper();
    iObject::connect(context, &iINCContext::stateChanged, helper, &ReconnectionHelper::onStateChanged);
    context->connectTo(iString("tcp://127.0.0.1:9098"));
    waitForState(helper, iINCContext::STATE_CONNECTED, 2000);

    iINCStream* stream = new iINCStream(iString("TestStream"), context);
    iObject::connect(stream, &iINCStream::stateChanged, helper, &ReconnectionHelper::onStreamStateChanged);
    EXPECT_TRUE(stream->attach(iINCChannel::MODE_WRITE));
    stream->detach();
    EXPECT_EQ(iINCStream::STATE_DETACHED, stream->state());

    // The allocation the server still answers changes nothing
    waitForStreamState(helper, iINCStream::STATE_ATTACHED, 500);
    EXPECT_EQ(iINCStream::STATE_DETACHED, stream->state());
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_EQ((std::vector<iINCStream::State>{iINCStream::STATE_ATTACHING, iINCStream::STATE_DETACHED}),
                  helper->streamStates);
    }

    delete stream;
    delete context;
    delete helper;
    delete server;
}

TEST_F(INCReconnectionTest, DetachedStreamStaysDetachedAcrossReconnection)
{
    TestEchoServer* server = new TestEchoServer();
    ASSERT_EQ(server->listenOn(iString("tcp://127.0.0.1:9099")), 0);

    iINCContext* context = new iINCContext(iString("TestClient"));
    iINCContextConfig ctxConfig;
    ctxConfig.setAutoReconnect(true);
    ctxConfig.setReconnectIntervalMs(100);
    ctxConfig.setMaxReconnectIntervalMs(200);
    ctxConfig.setMaxReconnectAttempts(20);
    context->setConfig(ctxConfig);

    ReconnectionHelper* helper = new ReconnectionHelper();
    iObject::connect(context, &iINCContext::stateChanged, helper, &ReconnectionHelper::onStateChanged);
    context->connectTo(iString("tcp://127.0.0.1:9099"));
    waitForState(helper, iINCContext::STATE_CONNECTED, 2000);

    // Detached before the server allocated the channel, so no release is confirmed either
    iINCStream* stream = new iINCStream(iString("TestStream"), context);
    iObject::connect(stream, &iINCStream::stateChanged, helper, &ReconnectionHelper::onStreamStateChanged);
    EXPECT_TRUE(stream->attach(iINCChannel::MODE_WRITE));
    stream->detach();
    {
        iScopedLock<iMutex> lock(helper->mutex);
        helper->streamStates.clear();
    }

    server->close();
    delete server;
    waitForState(helper, iINCContext::STATE_CONNECTING, 2000);
    server = new TestEchoServer();
    EXPECT_EQ(server->listenOn(iString("tcp://127.0.0.1:9099")), 0);
    waitForState(helper, iINCContext::STATE_CONNECTED, 5000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->connected);
    }

    // A reattach would start one reattach interval after the context connected again
    waitForStreamState(helper, iINCStream::STATE_ATTACHED, 1000);
    EXPECT_EQ(iINCStream::STATE_DETACHED, stream->state());
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->streamStates.empty());
    }

    delete stream;
    delete context;
    delete helper;
    delete server;
}

TEST_F(INCReconnectionTest, ConfigChangeWaitsForTheConnectionToEnd)
{
    TestEchoServer* server = new TestEchoServer();
    ASSERT_EQ(server->listenOn(iString("tcp://127.0.0.1:9097")), 0);

    iINCContext* context = new iINCContext(iString("TestClient"));
    iINCContextConfig ctxConfig;
    ctxConfig.setAutoReconnect(true);
    ctxConfig.setReconnectIntervalMs(100);
    ctxConfig.setMaxReconnectIntervalMs(200);
    ctxConfig.setMaxReconnectAttempts(20);
    context->setConfig(ctxConfig);

    ReconnectionHelper* helper = new ReconnectionHelper();
    iObject::connect(context, &iINCContext::stateChanged, helper, &ReconnectionHelper::onStateChanged);
    context->connectTo(iString("tcp://127.0.0.1:9097"));
    waitForState(helper, iINCContext::STATE_CONNECTED, 2000);

    // The IO thread reads the configuration while the connection lives, so this one is ignored
    iINCContextConfig noRetry = ctxConfig;
    noRetry.setAutoReconnect(false);
    context->setConfig(noRetry);

    server->close();
    delete server;

    // Still retrying, as the configuration it connected with says
    waitForState(helper, iINCContext::STATE_CONNECTING, 2000);
    EXPECT_EQ(iINCContext::STATE_CONNECTING, context->state());

    delete context;
    delete helper;
}

TEST_F(INCReconnectionTest, ConnectToStartsRetriesAfresh)
{
    SilentListener listener(9096);
    ASSERT_TRUE(listener.listening());

    iINCContext* context = new iINCContext(iString("TestClient"));
    iINCContextConfig ctxConfig;
    ctxConfig.setAutoReconnect(true);
    ctxConfig.setReconnectIntervalMs(10);
    ctxConfig.setMaxReconnectIntervalMs(20);
    ctxConfig.setMaxReconnectAttempts(1);
    ctxConfig.setConnectTimeoutMs(100);
    context->setConfig(ctxConfig);

    ReconnectionHelper* helper = new ReconnectionHelper();
    iObject::connect(context, &iINCContext::stateChanged, helper, &ReconnectionHelper::onStateChanged);
    iObject::connect(context, &iINCContext::disconnected, helper, &ReconnectionHelper::onDisconnected);

    // Nothing answers, so the attempt and its one retry both run into the connect timeout
    context->connectTo(iString("tcp://127.0.0.1:9096"));
    waitForState(helper, iINCContext::STATE_FAILED, 5000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->failed);
        EXPECT_EQ(2, helper->disconnects);
        helper->disconnects = 0;
    }

    // The retries used up before do not count against the new call
    context->connectTo(iString("tcp://127.0.0.1:9096"));
    waitForState(helper, iINCContext::STATE_FAILED, 5000);
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->failed);
        EXPECT_EQ(2, helper->disconnects);
    }

    delete context;
    delete helper;
}

TEST_F(INCReconnectionTest, CloseIsFinalWithRetriesLeft)
{
    TestEchoServer* server = new TestEchoServer();
    ASSERT_EQ(server->listenOn(iString("tcp://127.0.0.1:9100")), 0);

    iINCContext* context = new iINCContext(iString("TestClient"));
    iINCContextConfig ctxConfig;
    ctxConfig.setAutoReconnect(true);
    ctxConfig.setMaxReconnectAttempts(20);
    context->setConfig(ctxConfig);

    ReconnectionHelper* helper = new ReconnectionHelper();
    iObject::connect(context, &iINCContext::stateChanged, helper, &ReconnectionHelper::onStateChanged);
    context->connectTo(iString("tcp://127.0.0.1:9100"));
    waitForState(helper, iINCContext::STATE_CONNECTED, 2000);
    ASSERT_EQ(iINCContext::STATE_CONNECTED, context->state());

    // Retries are left, yet nothing follows a close
    context->close();
    EXPECT_EQ(iINCContext::STATE_TERMINATED, context->state());
    {
        iScopedLock<iMutex> lock(helper->mutex);
        EXPECT_TRUE(helper->disconnected);
    }

    // Nor does a configuration allowing more retries change that; only connectTo() starts over
    ctxConfig.setMaxReconnectAttempts(40);
    context->setConfig(ctxConfig);
    EXPECT_EQ(iINCContext::STATE_TERMINATED, context->state());

    delete context;
    delete helper;
    delete server;
}

namespace {

/// Leaves every call unanswered, so that it stays pending until the connection ends
class SilentServer : public TestEchoServer
{
    IX_OBJECT(SilentServer)
public:
    // The IO threads still call handleMethod() until then, too late for the base destructor
    ~SilentServer() { close(); }
protected:
    void handleMethod(iINCConnection*, xuint32, const iString&, xuint16, const iByteArray&) override {}
};

/// Closes itself once its pending call fails, a usual reaction to a lost connection
class ClosingContext : public iINCContext
{
    IX_OBJECT(ClosingContext)
public:
    explicit ClosingContext(bool ioThread) : iINCContext(iString("TestClient")), callbacks(0)
    {
        iINCContextConfig config;
        config.setEnableIOThread(ioThread);
        config.setAutoReconnect(true);
        config.setMaxReconnectAttempts(20);
        setConfig(config);
    }

    bool callPending()
    {
        iSharedDataPointer<iINCOperation> op = callMethod(iString("never"), 1, iByteArray(), 30000);
        if (!op) return false;
        op->setFinishedCallback(&ClosingContext::onFinished, this);
        return true;
    }

    int callbacks;

private:
    static void onFinished(iINCOperation* op, void* userData)
    {
        EXPECT_EQ(iINCOperation::STATE_FAILED, op->getState());
        ClosingContext* self = static_cast<ClosingContext*>(userData);
        ++self->callbacks;
        self->close();
    }
};

} // namespace

// Closing fails the pending calls, whose callbacks then run in the middle of it
TEST_F(INCReconnectionTest, CallbackMayCloseAContextThatIsClosing)
{
    const iString url("tcp://127.0.0.1:9101");
    for (int mode = 0; mode < 4; ++mode) {
        const bool ioThread = (mode & 1) != 0;
        const bool serverEnds = (mode & 2) != 0;
        SCOPED_TRACE(::testing::Message() << "ioThread=" << ioThread << " serverEnds=" << serverEnds);

        SilentServer server;
        ASSERT_EQ(0, server.listenOn(url));
        ClosingContext context(ioThread);
        ReconnectionHelper helper;
        iObject::connect(&context, &iINCContext::stateChanged, &helper, &ReconnectionHelper::onStateChanged);
        iObject::connect(&context, &iINCContext::disconnected, &helper, &ReconnectionHelper::onDisconnected);
        ASSERT_EQ(0, context.connectTo(url));
        waitForState(&helper, iINCContext::STATE_CONNECTED, 2000);
        ASSERT_TRUE(context.callPending());

        if (serverEnds)
            server.close();
        else
            context.close();
        waitForState(&helper, iINCContext::STATE_TERMINATED, 2000);

        // The callback's close() is final: the outer one neither reports a failure nor retries
        EXPECT_EQ(iINCContext::STATE_TERMINATED, context.state());
        EXPECT_EQ(1, context.callbacks);
        EXPECT_EQ(1, helper.disconnects);
    }
}

// The slots of that inner close() may connect again; the outer one must leave the new connection alone
TEST_F(INCReconnectionTest, CallbackMayReconnectAContextThatIsClosing)
{
    const iString url("tcp://127.0.0.1:9101");
    for (int ioThread = 0; ioThread < 2; ++ioThread) {
        SCOPED_TRACE(ioThread);

        SilentServer server;
        ASSERT_EQ(0, server.listenOn(url));
        int disconnects = 0; // outlives the context, whose destructor disconnects once more
        ClosingContext context(ioThread != 0);
        ReconnectionHelper helper;
        iObject::connect(&context, &iINCContext::stateChanged, &helper, &ReconnectionHelper::onStateChanged);
        iObject::connect(&context, &iINCContext::disconnected, &context, [&]() {
            if (0 == disconnects++)
                EXPECT_EQ(0, context.connectTo(url));
        });
        ASSERT_EQ(0, context.connectTo(url));
        waitForState(&helper, iINCContext::STATE_CONNECTED, 2000);
        ASSERT_TRUE(context.callPending());

        context.close();
        EXPECT_EQ(iINCContext::STATE_CONNECTING, context.state());
        waitForState(&helper, iINCContext::STATE_CONNECTED, 2000);
        EXPECT_EQ(iINCContext::STATE_CONNECTED, context.state());
        EXPECT_EQ(1, context.callbacks);
        EXPECT_EQ(1, disconnects);
    }
}
