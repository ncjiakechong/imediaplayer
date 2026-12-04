/**
 * @file test_iinccontext_unit.cpp
 * @brief Minimal unit tests for iINCContext
 */

#include <gtest/gtest.h>
#include <core/inc/iinccontext.h>
#include <core/inc/iincstream.h>
#include <core/kernel/icoreapplication.h>

using namespace iShell;

extern bool g_testINC;

class INCContextUnitTest : public ::testing::Test
{
protected:
    void SetUp() override {
        // Don't modify g_testINC - let command-line args control it
        if (!iCoreApplication::instance()) {
            static int argc = 1;
            static char* argv[] = {(char*)"test"};
            app = new iCoreApplication(argc, argv);
        }
    }

    void TearDown() override {
        // Don't reset g_testINC - it's controlled by command-line
    }

    iCoreApplication* app = nullptr;
};

TEST_F(INCContextUnitTest, BasicConstruction)
{
    iINCContext context(iString("TestClient"));
    EXPECT_EQ(context.state(), iINCContext::STATE_READY);
}

TEST_F(INCContextUnitTest, DisconnectWhenNotConnected)
{
    iINCContext context(iString("TestClient"));
    context.close();
    EXPECT_EQ(context.state(), iINCContext::STATE_READY);
}

TEST_F(INCContextUnitTest, MultipleDisconnectCalls)
{
    iINCContext context(iString("TestClient"));
    context.close();
    context.close();
    context.close();
    EXPECT_EQ(context.state(), iINCContext::STATE_READY);
}

TEST_F(INCContextUnitTest, InitialServerInfo)
{
    iINCContext context(iString("TestClient"));
    // Server name should be empty before connection
    EXPECT_TRUE(context.getServerName().isEmpty());
}

TEST_F(INCContextUnitTest, AckWithoutConnectionIsIgnored)
{
    iINCContext context(iString("TestClient"));
    iINCStream stream(iString("LateAck"), &context);
    // Data received before a disconnect can be acknowledged after it.
    stream.ackDataReceived(1, false, 0);
    EXPECT_EQ(iINCContext::STATE_READY, context.state());
}

TEST_F(INCContextUnitTest, ConstructAndDestructMultipleTimes)
{
    for (int i = 0; i < 5; ++i) {
        iINCContext* context = new iINCContext(iString("Client") + iString::number(i));
        EXPECT_EQ(context->state(), iINCContext::STATE_READY);
        delete context;
    }
}

TEST_F(INCContextUnitTest, ConnectWithInvalidURL)
{
    iINCContext context(iString("TestClient"));
    // Try to connect with invalid URL format
    context.connectTo(iString("invalid://malformed:url"));
    
    // Wait for processing
    iThread::msleep(100);
    
    // State should be FAILED or CONNECTING (if auto-reconnect is on)
    EXPECT_TRUE(context.state() == iINCContext::STATE_FAILED || 
                context.state() == iINCContext::STATE_CONNECTING);
}

TEST_F(INCContextUnitTest, ConnectWhileAlreadyConnecting)
{
    iINCContext context(iString("TestClient"));
    // First connect attempt
    context.connectTo(iString("tcp://127.0.0.1:9999"));
    
    // Try to connect again while first connection is in progress
    // Should fail or be ignored
    bool result = context.connectTo(iString("tcp://127.0.0.1:9998"));
    // Implementation should prevent double connect
}

TEST_F(INCContextUnitTest, CloseWhileConnecting)
{
    iINCContext context(iString("TestClient"));
    iINCContextConfig config;
    config.setAutoReconnect(false);
    context.setConfig(config);

    // Start connecting
    context.connectTo(iString("tcp://127.0.0.1:9999"));
    
    // Close while connecting
    context.close();
    
    // Should transition to closed/unconnected state
    iThread::msleep(50);
    EXPECT_EQ(context.state(), iINCContext::STATE_TERMINATED);
}
