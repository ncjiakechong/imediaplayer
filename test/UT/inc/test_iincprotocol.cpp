#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <future>
#include <memory>
#include <thread>
#include <core/inc/iincprotocol.h>
#include <core/inc/iincdevice.h>
#include <core/utils/ibytearray.h>
#include <core/inc/iinctagstruct.h>
#include <core/inc/iincmessage.h>
#include <core/inc/iincerror.h>
#include <core/inc/iincoperation.h>
#include <core/inc/iincconnection.h>
#include <core/inc/iincserver.h>
#include <core/inc/iincrouter.h>
#include <core/inc/iinccontext.h>
#include <core/inc/iincstream.h>
#include <core/inc/iinchandshake.h>
#include <core/kernel/icoreapplication.h>
#include <core/kernel/ievent.h>
#include <chrono>
#include <poll.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/un.h>
#include <unistd.h>
#include <core/io/imemblock.h>
#include <core/io/ilog.h>
#include <core/utils/iarraydata.h>
#include <core/kernel/ieventdispatcher.h>
#include <core/kernel/ieventloop.h>
#include <core/thread/ithread.h>
#include <core/thread/ithreadstorage.h>
#include <core/thread/isemaphore.h>
#include "thread/ithread_p.h"
#include "thread/ieventdispatcher_generic.h"

using namespace iShell;

// Mock Device
class MockINCDevice : public iINCDevice {
public:
    MockINCDevice() : iINCDevice(iINCDevice::ROLE_CLIENT) {
        setOpenMode(ReadWrite);
    }

    void setMode(OpenMode mode) {
        setOpenMode(mode);
    }

    iString peerAddress(bool withScheme = false) const override {
        if (withScheme) return "mock://localhost";
        return "mock://localhost";
    }
    bool isLocal() const override { return true; }

    // Mock implementation for new API
    xint64 writeMessage(const iINCMessage& msg, xint64 offset) override {
        iINCMessageHeader header = msg.header();
        iByteArray d;
        d.append((const char*)&header, sizeof(header));
        d.append(msg.payload().data());
        
        if (offset >= d.size()) return 0;
        return writeData(d.mid(offset));
    }
    
    // iIODevice implementation
    iByteArray readData(xint64 maxlen, xint64* readErr) override { 
        xint64 len = std::min((xint64)readBuffer.size(), maxlen);
        iByteArray result;
        if (len > 0) {
            result = readBuffer.left(len);
            readBuffer.remove(0, len);
        }
        return result;
    }

    xint64 writeData(const iByteArray& data) override { 
        if (simulateWriteError) return -1;
        
        if (failOnWriteCount > 0) {
            failOnWriteCount--;
            if (failOnWriteCount == 0) {
                return -1;
            }
        }

        if (writeBudget >= 0) {
            const xint64 len = std::min((xint64)data.size(), writeBudget);
            writeBudget -= len;
            lastWrittenData.append(data.left(len));
            return len;
        }

        if (maxWriteSize > 0) {
            xint64 len = std::min((xint64)data.size(), maxWriteSize);
            lastWrittenData.append(data.left(len));
            return len;
        }
        lastWrittenData.append(data);
        return data.size(); 
    }

    // iINCDevice implementation
    bool startEventMonitoring(iEventDispatcher* dispatcher) override { return true; }
    void configEventAbility(bool read, bool write) override {
        if (write && (maxWriteSize > 0 || writeBudget >= 0)) {
            // If we are asked to monitor write, it means protocol wants to write more.
            // We can simulate readyWrite later or immediately if we want.
            // For now, let's just track it.
            writeEnabled = true;
        }
    }

public:
    iByteArray lastWrittenData;
    iByteArray readBuffer;
    xint64 maxWriteSize = -1; // -1 means unlimited
    xint64 writeBudget = -1;  // Bytes the peer still takes in total; -1 means unlimited
    int failOnWriteCount = 0; // 0 means disabled. If > 0, fail when it reaches 1.
    bool writeEnabled = false;
    bool simulateWriteError = false;
    
    void simulateDataReceived(const iByteArray& data) {
        readBuffer.append(data);
        processBuffer();
    }

    void processBuffer() {
         while (static_cast<xint32>(readBuffer.size()) >= sizeof(iINCMessageHeader)) {
             iINCMessage tempMsg(INC_MSG_INVALID, 0, 0);
             xint32 payloadLength = tempMsg.parseHeader(iByteArrayView(readBuffer.constData(), sizeof(iINCMessageHeader)));
             
             if (payloadLength < 0) {
                 readBuffer.clear();
                 errorOccurred(INC_ERROR_PROTOCOL_ERROR);
                 return;
             }
             
             if (payloadLength > iINCMessageHeader::MAX_MESSAGE_SIZE) {
                 readBuffer.clear();
                 errorOccurred(INC_ERROR_MESSAGE_TOO_LARGE);
                 return;
             }
             
             if (static_cast<xint32>(readBuffer.size()) >= sizeof(iINCMessageHeader) + payloadLength) {
                 iINCMessage msg(INC_MSG_INVALID, 0, 0);
                 msg.parseHeader(iByteArrayView(readBuffer.constData(), sizeof(iINCMessageHeader)));
                 if (payloadLength > 0) {
                     msg.payload().setData(readBuffer.mid(sizeof(iINCMessageHeader), payloadLength));
                 }
                 
                 readBuffer.remove(0, sizeof(iINCMessageHeader) + payloadLength);
                 messageReceived(msg);
             } else {
                 break; // Not enough data for payload
             }
         }
    }
    
    void simulateReadyWrite() {
        if (writeEnabled) {
            bytesWritten(0); // Emit signal
        }
    }
};

class INCProtocolUnitTest : public ::testing::Test {
protected:
    void SetUp() override {
        device = new MockINCDevice();
        // Protocol takes ownership of device
        protocol = new iINCProtocol(device, false); 
    }

    void TearDown() override {
        delete protocol; // Deletes device too
        protocol = nullptr;
        device = nullptr;

        if (iEventDispatcher::instance()) {
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
        }
    }

    MockINCDevice* device;
    iINCProtocol* protocol;
};

class ProtocolEventLoopThread : public iThread {
public:
    void sendOperation(iINCProtocol* protocol, iINCMessage message,
                       iSharedDataPointer<iINCOperation>* operation) {
        *operation = protocol->sendMessage(message);
    }
    void hold(iSemaphore* entered, iSemaphore* release) {
        entered->release();
        release->acquire();
    }
    void destroyProtocol(iINCProtocol* target, iSemaphore* done) {
        delete target;
        done->release();
    }
    void holdAndDestroyProtocol(iINCProtocol* target, iSemaphore* entered,
                                iSemaphore* release, iSemaphore* done) {
        entered->release();
        release->acquire();
        delete target;
        done->release();
    }
    void countTimers(iObject* target, int* count) {
        iEventDispatcher_generic* dispatcher = static_cast<iEventDispatcher_generic*>(iThread::currentThread()->eventDispatcher());
        *count = dispatcher ? static_cast<int>(dispatcher->registeredTimers(target).size()) : -1;
    }
    void setTimeoutWhenReady(iSemaphore* entered, iSemaphore* ready,
                             iSharedDataPointer<iINCOperation>* operation) {
        entered->release();
        ready->acquire();
        (*operation)->setTimeout(25);
    }
protected:
    void run() override { exec(); }
};

using OperationRegression = INCProtocolUnitTest;

TEST_F(OperationRegression, ReplyCallbackCanDeleteProtocol)
{
    iINCMessage request(INC_MSG_PING, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(request);
    ASSERT_TRUE(operation);
    operation->setFinishedCallback([](iINCOperation*, void* data) {
        iINCProtocol** owner = static_cast<iINCProtocol**>(data);
        iINCProtocol* target = *owner;
        *owner = nullptr;
        delete target;
    }, &protocol);
    iINCMessage reply(INC_MSG_PONG, 1, operation->sequenceNumber());
    device->messageReceived(reply);
    device = nullptr;
    EXPECT_EQ(nullptr, protocol);
    EXPECT_EQ(iINCOperation::STATE_DONE, operation->getState());
}

TEST_F(OperationRegression, CancellationCallbackCanDeleteProtocolWithPendingOperations)
{
    struct CallbackData {
        iINCProtocol** owner;
        int calls;
    } data = { &protocol, 0 };
    iSharedDataPointer<iINCOperation> operations[2];
    for (int index = 0; index < 2; ++index) {
        iINCMessage request(INC_MSG_PING, 1, protocol->nextSequence());
        operations[index] = protocol->sendMessage(request);
        ASSERT_TRUE(operations[index]);
        operations[index]->setFinishedCallback([](iINCOperation*, void* userdata) {
            CallbackData* data = static_cast<CallbackData*>(userdata);
            ++data->calls;
            iINCProtocol* target = *data->owner;
            *data->owner = nullptr;
            delete target;
        }, &data);
    }
    protocol->cancelAllOperations(INC_ERROR_DISCONNECTED);
    device = nullptr;
    EXPECT_EQ(nullptr, protocol);
    EXPECT_EQ(2, data.calls);
    for (int index = 0; index < 2; ++index)
        EXPECT_NE(iINCOperation::STATE_RUNNING, operations[index]->getState());
}

TEST_F(OperationRegression, QueuedCancellationCallbackCanDeleteProtocol)
{
    iSharedDataPointer<iINCOperation> cancelled =
        protocol->sendMessage(iINCMessage(INC_MSG_PING, 1, protocol->nextSequence()));
    iSharedDataPointer<iINCOperation> pending =
        protocol->sendMessage(iINCMessage(INC_MSG_PING, 1, protocol->nextSequence()));
    ASSERT_TRUE(cancelled);
    ASSERT_TRUE(pending);
    cancelled->setFinishedCallback([](iINCOperation* completed, void* data) {
        EXPECT_EQ(iINCOperation::STATE_CANCELLED, completed->getState());
        iINCProtocol** owner = static_cast<iINCProtocol**>(data);
        iINCProtocol* target = *owner;
        *owner = nullptr;
        delete target;
    }, &protocol);

    cancelled->cancel();
    ASSERT_NE(nullptr, protocol);
    EXPECT_EQ(iINCOperation::STATE_RUNNING, cancelled->getState());
    iCoreApplication::dispatchPostedEvents(protocol, iEvent::MetaCall);
    EXPECT_EQ(nullptr, protocol);
    EXPECT_EQ(iINCOperation::STATE_CANCELLED, cancelled->getState());
    EXPECT_EQ(iINCOperation::STATE_CANCELLED, pending->getState());
}

/// Sends another request each time one finishes, as a sender keeping a window of requests in flight
/// does; a request refused at once leaves it nothing to wait for, which ends the chain
struct RefillingSender
{
    iINCProtocol* protocol;
    int finished;
    int refused;

    static void onFinished(iINCOperation*, void* data)
    {
        RefillingSender* sender = static_cast<RefillingSender*>(data);
        // Bounds the run should every request sent here be cancelled in turn
        if (++sender->finished > 100)
            return;

        iINCMessage request(INC_MSG_PING, 1, sender->protocol->nextSequence());
        iSharedDataPointer<iINCOperation> next = sender->protocol->sendMessage(request);
        ASSERT_TRUE(next);
        if (iINCOperation::STATE_RUNNING == next->getState()) {
            next->setFinishedCallback(&RefillingSender::onFinished, sender);
            return;
        }
        EXPECT_EQ(INC_ERROR_DISCONNECTED, next->errorCode());
        ++sender->refused;
    }
};

TEST_F(OperationRegression, CancellationEndsThoughCallbacksSendAgain)
{
    RefillingSender sender = { protocol, 0, 0 };
    iSharedDataPointer<iINCOperation> operations[2];
    for (int index = 0; index < 2; ++index) {
        iINCMessage request(INC_MSG_PING, 1, protocol->nextSequence());
        operations[index] = protocol->sendMessage(request);
        ASSERT_TRUE(operations[index]);
        operations[index]->setFinishedCallback(&RefillingSender::onFinished, &sender);
    }

    protocol->cancelAllOperations(INC_ERROR_DISCONNECTED);
    EXPECT_EQ(2, sender.finished);
    EXPECT_EQ(2, sender.refused);
}

TEST_F(OperationRegression, DeletionEndsThoughCallbacksSendAgain)
{
    RefillingSender sender = { protocol, 0, 0 };
    iINCMessage request(INC_MSG_PING, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(request);
    ASSERT_TRUE(operation);
    operation->setFinishedCallback(&RefillingSender::onFinished, &sender);

    delete protocol;
    protocol = nullptr;
    device = nullptr;
    EXPECT_EQ(1, sender.finished);
    EXPECT_EQ(1, sender.refused);
}

TEST_F(OperationRegression, WriteFailureCallbackCanDeleteProtocol)
{
    device->setMode(iIODevice::ReadOnly);
    iINCMessage request(INC_MSG_PING, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(request);
    ASSERT_TRUE(operation);
    operation->setFinishedCallback([](iINCOperation*, void* data) {
        iINCProtocol** owner = static_cast<iINCProtocol**>(data);
        iINCProtocol* target = *owner;
        *owner = nullptr;
        delete target;
    }, &protocol);
    device->simulateWriteError = true;
    device->setMode(iIODevice::ReadWrite);
    device->bytesWritten(0);
    device = nullptr;
    EXPECT_EQ(nullptr, protocol);
    EXPECT_EQ(iINCOperation::STATE_FAILED, operation->getState());
    EXPECT_EQ(INC_ERROR_WRITE_FAILED, operation->errorCode());
}

TEST_F(OperationRegression, BinaryDataSlotCanDeleteProtocol)
{
    iObject receiver;
    ASSERT_TRUE(iObject::connect(protocol, &iINCProtocol::binaryDataReceived, &receiver,
        [this](xuint32, xuint32, bool, xint64, iByteArray) {
            iINCProtocol* target = protocol;
            protocol = nullptr;
            delete target;
        }));
    iINCMessage frame(INC_MSG_BINARY_DATA, 1, 7);
    frame.setFlags(INC_MSG_FLAG_NOACK);
    frame.payload().putInt64(0);
    frame.payload().putBytes(iByteArray("payload"));
    device->messageReceived(frame);
    device = nullptr;
    EXPECT_EQ(nullptr, protocol);
}

TEST_F(OperationRegression, CallbackCanBeRegisteredAfterSynchronousRejection)
{
    iINCMessage message(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    message.payload().putBytes(iByteArray(iINCMessageHeader::MAX_MESSAGE_SIZE, 'x'));
    int calls = 0;
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(message);
    ASSERT_TRUE(operation);
    operation->setFinishedCallback(
        [](iINCOperation* completed, void* data) {
            EXPECT_EQ(INC_ERROR_MESSAGE_TOO_LARGE, completed->errorCode());
            ++*static_cast<int*>(data);
        }, &calls);
    EXPECT_EQ(1, calls);
    operation->cancel();
    EXPECT_EQ(1, calls);
}

TEST_F(OperationRegression, CallbackRegistrationRacesCompletionWithoutDuplicate)
{
    for (int round = 0; round < 200; ++round) {
        iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
        iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(request);
        ASSERT_TRUE(operation);
        std::atomic<bool> start(false);
        std::atomic<int> calls(0);
        operation->cancel();
        std::thread registration([&]() {
            while (!start.load()) std::this_thread::yield();
            operation->setFinishedCallback([](iINCOperation*, void* data) {
                ++*static_cast<std::atomic<int>*>(data);
            }, &calls);
        });
        start.store(true);
        iCoreApplication::dispatchPostedEvents(protocol, iEvent::MetaCall);
        registration.join();
        EXPECT_EQ(1, calls.load());
        operation->setFinishedCallback(nullptr);
        protocol->releaseOperation(operation.data());
    }
}

TEST_F(OperationRegression, CallbackCanReleaseLastExternalReference)
{
    iINCMessage message(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    message.payload().setData(iByteArray(iINCMessageHeader::MAX_MESSAGE_SIZE + 1, 'x'));
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(message);
    ASSERT_TRUE(operation);
    iINCOperation* storage = operation.data();
    operation->setFinishedCallback([](iINCOperation* completed, void* data) {
        static_cast<iSharedDataPointer<iINCOperation>*>(data)->reset();
        EXPECT_EQ(1, completed->count());
        EXPECT_EQ(iINCOperation::STATE_FAILED, completed->getState());
        EXPECT_EQ(INC_ERROR_MESSAGE_TOO_LARGE, completed->errorCode());
    }, &operation);
    EXPECT_FALSE(operation);
    operation = protocol->sendMessage(message);
    ASSERT_TRUE(operation);
    EXPECT_EQ(storage, operation.data());
    int calls = 0;
    operation->setFinishedCallback([](iINCOperation*, void* data) {
        ++*static_cast<int*>(data);
    }, &calls);
    EXPECT_EQ(1, calls);
}

TEST_F(OperationRegression, CallbackClearingRacesCompletion)
{
    for (int round = 0; round < 200; ++round) {
        std::atomic<int> calls(0);
        iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
        iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(request);
        ASSERT_TRUE(operation);
        operation->setFinishedCallback([](iINCOperation*, void* data) {
            ASSERT_NE(nullptr, data);
            ++*static_cast<std::atomic<int>*>(data);
        }, &calls);
        std::atomic<bool> start(false);
        operation->cancel();
        std::thread clearing([&]() {
            while (!start.load()) std::this_thread::yield();
            operation->setFinishedCallback(nullptr);
        });
        start.store(true);
        iCoreApplication::dispatchPostedEvents(protocol, iEvent::MetaCall);
        clearing.join();
        EXPECT_EQ(iINCOperation::STATE_CANCELLED, operation->getState());
        EXPECT_LE(calls.load(), 1);
        protocol->releaseOperation(operation.data());
    }
}

TEST_F(OperationRegression, LateCallbackRunsInlineOnRegisteringThread)
{
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    worker.start();
    iINCMessage message(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(message);
    EXPECT_TRUE(iObject::invokeMethod(protocol, &iINCProtocol::cancelAllOperations,
                                     static_cast<int>(INC_OK), BlockingQueuedConnection));
    std::promise<xintptr> invoked;
    std::future<xintptr> callbackThread = invoked.get_future();
    operation->setFinishedCallback([](iINCOperation*, void* data) {
        static_cast<std::promise<xintptr>*>(data)->set_value(iThread::currentThreadHd());
    }, &invoked);
    const std::future_status result = callbackThread.wait_for(std::chrono::milliseconds(0));
    EXPECT_EQ(std::future_status::ready, result);
    if (result == std::future_status::ready)
        EXPECT_EQ(iThread::currentThreadHd(), callbackThread.get());
    operation->setFinishedCallback(nullptr);
    worker.exit();
    EXPECT_TRUE(worker.wait(3000));
    EXPECT_TRUE(device->moveToThread(iThread::currentThread()));
    EXPECT_TRUE(protocol->moveToThread(iThread::currentThread()));
}

TEST_F(OperationRegression, OneWayEventsDoNotAccumulateOperations)
{
    const xuint64 before = protocol->metrics().snapshot().operationsCreated;
    for (int index = 0; index < 1000; ++index) {
        iINCMessage message(INC_MSG_EVENT, 1, protocol->nextSequence());
        EXPECT_FALSE(protocol->sendMessage(message));
    }
    EXPECT_EQ(before, protocol->metrics().snapshot().operationsCreated);
}

TEST_F(OperationRegression, ForwardedRequestsDoNotAccumulateOperations)
{
    const xuint64 before = protocol->metrics().snapshot().operationsCreated;
    for (int index = 0; index < 1000; ++index) {
        iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
        protocol->forwardMessage(request);
    }
    EXPECT_EQ(before, protocol->metrics().snapshot().operationsCreated);
}

TEST_F(OperationRegression, RequestRepeatingASequenceInFlightFails)
{
    iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> waiting = protocol->sendMessage(request);
    iSharedDataPointer<iINCOperation> repeated = protocol->sendMessage(request);
    ASSERT_TRUE(waiting);
    ASSERT_TRUE(repeated);
    EXPECT_EQ(iINCOperation::STATE_FAILED, repeated->getState());
    EXPECT_EQ(INC_ERROR_SEQUENCE_ERROR, repeated->errorCode());

    // The reply still settles the operation that was in flight
    iINCMessage reply(INC_MSG_METHOD_REPLY, 1, request.sequenceNumber());
    device->messageReceived(reply);
    EXPECT_EQ(iINCOperation::STATE_DONE, waiting->getState());
}

TEST_F(OperationRegression, QueuedControlsCannotActOnAnOperationWithTheSameSequence)
{
    iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> waiting = protocol->sendMessage(request);
    ASSERT_TRUE(waiting);
    iSharedDataPointer<iINCOperation> repeated;
    std::thread submitter([&] {
        repeated = protocol->sendMessage(request);
        if (repeated) {
            repeated->setTimeout(60000);
            repeated->cancel();
        }
    });
    submitter.join();
    ASSERT_TRUE(repeated);

    iCoreApplication::dispatchPostedEvents(protocol, iEvent::MetaCall);
    EXPECT_EQ(iINCOperation::STATE_FAILED, repeated->getState());
    EXPECT_EQ(INC_ERROR_SEQUENCE_ERROR, repeated->errorCode());
    EXPECT_EQ(iINCOperation::STATE_RUNNING, waiting->getState());
    iEventDispatcher_generic* dispatcher = static_cast<iEventDispatcher_generic*>(iEventDispatcher::instance());
    EXPECT_TRUE(dispatcher->registeredTimers(protocol).empty());
}

TEST_F(OperationRegression, ReplyBeforeQueuedCancellationWins)
{
    iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(request);
    ASSERT_TRUE(operation);
    operation->cancel();
    EXPECT_EQ(iINCOperation::STATE_RUNNING, operation->getState());

    iINCMessage reply(INC_MSG_METHOD_REPLY, 1, request.sequenceNumber());
    device->messageReceived(reply);
    iCoreApplication::dispatchPostedEvents(protocol, iEvent::MetaCall);
    EXPECT_EQ(iINCOperation::STATE_DONE, operation->getState());
}

TEST_F(OperationRegression, CallbackRegistrationAfterReplyIsDelivered)
{
    int calls = 0;
    iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(request);
    ASSERT_TRUE(operation);
    operation->setTimeout(1000);
    iINCMessage reply(INC_MSG_METHOD_REPLY, 1, request.sequenceNumber());
    device->messageReceived(reply);
    operation->setFinishedCallback(
        [](iINCOperation* completed, void* data) {
            EXPECT_EQ(iINCOperation::STATE_DONE, completed->getState());
            ++*static_cast<int*>(data);
        }, &calls);
    EXPECT_EQ(1, calls);
    operation->setFinishedCallback(nullptr);
}

TEST_F(OperationRegression, CompletedStatePublishesResultToAnotherThread)
{
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    worker.start();
    for (xuint32 value = 1; value <= 256; ++value) {
        iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
        iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(request);
        iINCMessage reply(INC_MSG_METHOD_REPLY, 1, request.sequenceNumber());
        reply.payload().putUint32(value);
        EXPECT_TRUE(iObject::invokeMethod(device, &iINCDevice::messageReceived, reply, QueuedConnection));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (operation->getState() == iINCOperation::STATE_RUNNING
               && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        EXPECT_EQ(iINCOperation::STATE_DONE, operation->getState());
        if (operation->getState() != iINCOperation::STATE_DONE)
            break;
        iINCTagStruct result = operation->resultData();
        xuint32 received = 0;
        EXPECT_TRUE(result.getUint32(received));
        EXPECT_EQ(value, received);
        EXPECT_EQ(INC_OK, operation->errorCode());
    }
    EXPECT_TRUE(iObject::invokeMethod(device, &iObject::thread, BlockingQueuedConnection));
    worker.exit();
    EXPECT_TRUE(worker.wait(3000));
    EXPECT_TRUE(device->moveToThread(iThread::currentThread()));
    EXPECT_TRUE(protocol->moveToThread(iThread::currentThread()));
}

TEST_F(OperationRegression, RejectedOperationsInvokeInlineAndReuseStorage)
{
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    worker.start();
    iINCOperation* previous = nullptr;
    for (int round = 0; round < 2; ++round) {
        SCOPED_TRACE(round);
        iINCMessage message(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
        message.payload().setData(iByteArray(iINCMessageHeader::MAX_MESSAGE_SIZE + 1, 'x'));
        std::promise<xintptr> invoked;
        std::future<xintptr> callbackThread = invoked.get_future();
        iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(message);
        EXPECT_TRUE(operation);
        if (!operation)
            break;
        operation->setFinishedCallback(
            [](iINCOperation* completed, void* data) {
                EXPECT_EQ(iINCOperation::STATE_FAILED, completed->getState());
                EXPECT_EQ(INC_ERROR_MESSAGE_TOO_LARGE, completed->errorCode());
                static_cast<std::promise<xintptr>*>(data)->set_value(iThread::currentThreadHd());
            }, &invoked);
        if (previous)
            EXPECT_EQ(previous, operation.data());
        previous = operation.data();
        const std::future_status result = callbackThread.wait_for(std::chrono::milliseconds(0));
        EXPECT_EQ(std::future_status::ready, result);
        if (result == std::future_status::ready)
            EXPECT_EQ(iThread::currentThreadHd(), callbackThread.get());
        operation->setFinishedCallback(nullptr);
        operation.reset();
        EXPECT_TRUE(iObject::invokeMethod(device, &iObject::thread, BlockingQueuedConnection));
    }
    worker.exit();
    EXPECT_TRUE(worker.wait(3000));
    EXPECT_TRUE(device->moveToThread(iThread::currentThread()));
    EXPECT_TRUE(protocol->moveToThread(iThread::currentThread()));
    EXPECT_TRUE(device->lastWrittenData.isEmpty());
}

TEST_F(OperationRegression, ShutdownCancellationPreservesCallbackCleanup)
{
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    worker.start();
    int calls = 0;
    iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(request);
    operation->setFinishedCallback(
        [](iINCOperation*, void* data) { ++*static_cast<int*>(data); }, &calls);
    EXPECT_TRUE(iObject::invokeMethod(device, &iObject::thread, BlockingQueuedConnection));
    worker.exit();
    EXPECT_TRUE(worker.wait(3000));
    EXPECT_TRUE(device->moveToThread(iThread::currentThread()));
    EXPECT_TRUE(protocol->moveToThread(iThread::currentThread()));
    protocol->cancelAllOperations(INC_ERROR_DISCONNECTED);
    EXPECT_EQ(1, calls);
    operation->cancel();
    EXPECT_EQ(1, calls);
    operation->setFinishedCallback(nullptr);
}

TEST_F(OperationRegression, HelperSurvivesThreadObjectDestruction)
{
    iSharedDataPointer<iINCOperation> operation;
    int calls = 0;
    {
        ProtocolEventLoopThread worker;
        ASSERT_TRUE(device->moveToThread(&worker));
        ASSERT_TRUE(protocol->moveToThread(&worker));
        worker.start();
        iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
        EXPECT_TRUE(iObject::invokeMethod(&worker, &ProtocolEventLoopThread::sendOperation,
                                         protocol, request, &operation, BlockingQueuedConnection));
        operation->setFinishedCallback([](iINCOperation* completed, void* data) {
            EXPECT_EQ(iINCOperation::STATE_FAILED, completed->getState());
            EXPECT_EQ(INC_ERROR_DISCONNECTED, completed->errorCode());
            ++*static_cast<int*>(data);
        }, &calls);
        EXPECT_TRUE(iObject::invokeMethod(device, &iObject::thread, BlockingQueuedConnection));
        worker.exit();
        EXPECT_TRUE(worker.wait(3000));
        EXPECT_TRUE(device->moveToThread(iThread::currentThread()));
        EXPECT_TRUE(protocol->moveToThread(iThread::currentThread()));
    }
    protocol->cancelAllOperations(INC_ERROR_DISCONNECTED);
    EXPECT_EQ(1, calls);
    operation->setFinishedCallback(nullptr);
    operation.reset();
}

TEST_F(OperationRegression, ClearAfterOwnerExitSuppressesShutdownCallback)
{
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    worker.start();
    int calls = 0;
    iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(request);
    operation->setFinishedCallback(
        [](iINCOperation*, void* data) { ++*static_cast<int*>(data); }, &calls);
    EXPECT_TRUE(iObject::invokeMethod(device, &iObject::thread, BlockingQueuedConnection));
    worker.exit();
    EXPECT_TRUE(worker.wait(3000));
    operation->setFinishedCallback(nullptr);
    EXPECT_TRUE(device->moveToThread(iThread::currentThread()));
    EXPECT_TRUE(protocol->moveToThread(iThread::currentThread()));
    protocol->cancelAllOperations(INC_ERROR_DISCONNECTED);
    EXPECT_EQ(0, calls);
}

TEST_F(OperationRegression, ReleaseOnOtherThreadSurvivesOwnerThreadExit)
{
    ProtocolEventLoopThread worker;
    worker.start();
    iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation;
    ASSERT_TRUE(iObject::invokeMethod(&worker, &ProtocolEventLoopThread::sendOperation,
                                      protocol, request, &operation, BlockingQueuedConnection));
    ASSERT_TRUE(operation);
    iINCOperation* storage = operation.data();
    iCoreApplication::dispatchPostedEvents(nullptr, 0);
    protocol->cancelAllOperations(INC_ERROR_DISCONNECTED);

    iSemaphore entered, release;
    ASSERT_TRUE(iObject::invokeMethod(&worker, &ProtocolEventLoopThread::hold, &entered, &release, QueuedConnection));
    entered.acquire();
    operation.reset();
    // Operations have no thread affinity and recycle immediately on any thread.
    iSharedDataPointer<iINCOperation> next = protocol->sendMessage(request);
    EXPECT_EQ(storage, next.data());
    next.reset();
    worker.exit();
    release.release();
    ASSERT_TRUE(worker.wait(3000));
}

TEST_F(OperationRegression, ActiveOwnerReleaseDoesNotTakeTheLifecycleLock)
{
    iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    auto operation = protocol->sendMessage(request);
    ASSERT_TRUE(operation);
    iINCOperation* storage = operation.data();
    protocol->cancelAllOperations(INC_ERROR_DISCONNECTED);

    // Final release on another thread does not touch thread ownership or defer to an event loop.
    iSemaphore released;
    iMutex::ScopedLock lock(iThreadData::current()->ownership);
    std::thread releaser([&] {
        operation.reset();
        released.release();
    });
    EXPECT_TRUE(released.tryAcquire(1, 2000));
    lock.unlock();
    releaser.join();

    auto after = protocol->sendMessage(request);
    EXPECT_EQ(storage, after.data());
}

TEST_F(OperationRegression, ReleaseDuringFinalPassRecyclesImmediately)
{
    struct FinalPass : iObject {
        iSemaphore& entered;
        iSemaphore& resume;
        FinalPass(iSemaphore& entered, iSemaphore& resume) : entered(entered), resume(resume) {}
        ~FinalPass() override {
            entered.release();
            EXPECT_TRUE(resume.tryAcquire(1, 5000));
        }
    };
    iSemaphore entered, resume;
    ProtocolEventLoopThread worker;
    worker.start();
    iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation;
    EXPECT_TRUE(iObject::invokeMethod(&worker, &ProtocolEventLoopThread::sendOperation,
                                     protocol, request, &operation, BlockingQueuedConnection));
    iINCOperation* storage = operation.data();
    iCoreApplication::dispatchPostedEvents(nullptr);
    protocol->cancelAllOperations(INC_ERROR_DISCONNECTED);

    FinalPass* last = new FinalPass(entered, resume);
    EXPECT_TRUE(last->moveToThread(&worker));
    EXPECT_TRUE(iObject::connect(worker.eventDispatcher(), &iObject::destroyed, last, [last] {
        iCoreApplication::postEvent(last, new iEvent(iEvent::User));
        last->deleteLater();
    }, DirectConnection));
    worker.exit();
    EXPECT_TRUE(entered.tryAcquire(1, 3000));
    operation.reset();
    iSharedDataPointer<iINCOperation> during = protocol->sendMessage(
        iINCMessage(INC_MSG_METHOD_CALL, 1, protocol->nextSequence()));
    EXPECT_EQ(storage, during.data());
    resume.release();
    ASSERT_TRUE(worker.wait(5000));
}

TEST_F(OperationRegression, ExitingThreadsCanReleaseEachOthersOperations)
{
    struct ReleaseAtExit {
        iSharedDataPointer<iINCOperation>& peer;
        iSemaphore& entered;
        iSemaphore& start;
        iSemaphore& released;
        iSemaphore& finish;
        ~ReleaseAtExit() {
            entered.release();
            if (!start.tryAcquire(1, 5000))
                return;
            peer.reset();
            released.release();
            EXPECT_TRUE(finish.tryAcquire(1, 5000));
        }
    };
    struct Owner : ProtocolEventLoopThread {
        iThreadStorage<ReleaseAtExit*> tls;
        ReleaseAtExit* task;
        void run() override {
            tls.setLocalData(task);
            exec();
        }
    };
    iSemaphore entered, start, released, finish;
    iSharedDataPointer<iINCOperation> operations[2];
    iINCOperation* storage[2];
    Owner owners[2];
    for (int i = 0; i < 2; ++i) {
        owners[i].task = new ReleaseAtExit{operations[1 - i], entered, start, released, finish};
        owners[i].start();
        iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
        EXPECT_TRUE(iObject::invokeMethod(&owners[i], &ProtocolEventLoopThread::sendOperation,
                                         protocol, request, &operations[i], BlockingQueuedConnection));
        storage[i] = operations[i].data();
        EXPECT_NE(nullptr, storage[i]);
    }
    iCoreApplication::dispatchPostedEvents(protocol);
    protocol->cancelAllOperations(INC_ERROR_DISCONNECTED);
    for (auto& owner : owners)
        owner.exit();

    // Both exiting threads release each other's operations directly from TLS teardown.
    EXPECT_TRUE(entered.tryAcquire(2, 3000));
    start.release(2);
    EXPECT_TRUE(released.tryAcquire(2, 3000));
    iINCMessage request(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    auto first = protocol->sendMessage(request);
    auto second = protocol->sendMessage(request);
    EXPECT_TRUE((first.data() == storage[0] && second.data() == storage[1])
             || (first.data() == storage[1] && second.data() == storage[0]));
    finish.release(2);
    for (auto& owner : owners)
        EXPECT_TRUE(owner.wait(5000));
}

TEST_F(OperationRegression, CrossThreadTimeoutBeforeAndAfterIoDispatch)
{
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));

    // Case A: setTimeout() before sendMessageImpl() runs on protocol's IO thread.
    iINCMessage earlyReq(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> earlyOp = protocol->sendMessage(earlyReq);
    ASSERT_TRUE(earlyOp);
    struct TimeoutState {
        iSemaphore done;
        std::atomic<xintptr> callbackThread{0};
        std::atomic<int> calls{0};
    };
    TimeoutState earlyState;
    earlyOp->setFinishedCallback([](iINCOperation* completed, void* data) {
        TimeoutState* st = static_cast<TimeoutState*>(data);
        EXPECT_EQ(iINCOperation::STATE_TIMEOUT, completed->getState());
        st->callbackThread.store(iThread::currentThreadHd());
        ++st->calls;
        st->done.release();
    }, &earlyState);
    earlyOp->setTimeout(25);

    worker.start();
    ASSERT_TRUE(earlyState.done.tryAcquire(1, 3000));
    EXPECT_EQ(1, earlyState.calls.load());
    EXPECT_EQ(worker.threadHd(), earlyState.callbackThread.load());

    // Case B: setTimeout() after the operation is already installed in m_operations.
    iINCMessage lateReq(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> lateOp = protocol->sendMessage(lateReq);
    ASSERT_TRUE(lateOp);
    ASSERT_TRUE(iObject::invokeMethod(protocol, &iObject::thread, BlockingQueuedConnection));
    TimeoutState lateState;
    lateOp->setFinishedCallback([](iINCOperation* completed, void* data) {
        TimeoutState* st = static_cast<TimeoutState*>(data);
        EXPECT_EQ(iINCOperation::STATE_TIMEOUT, completed->getState());
        st->callbackThread.store(iThread::currentThreadHd());
        ++st->calls;
        st->done.release();
    }, &lateState);
    lateOp->setTimeout(25);

    ASSERT_TRUE(lateState.done.tryAcquire(1, 3000));
    EXPECT_EQ(1, lateState.calls.load());
    EXPECT_EQ(worker.threadHd(), lateState.callbackThread.load());
    EXPECT_EQ(2u, protocol->metrics().snapshot().operationsTimeout);

    earlyOp.reset();
    lateOp.reset();
    worker.exit();
    ASSERT_TRUE(worker.wait(3000));
    ASSERT_TRUE(device->moveToThread(iThread::currentThread()));
    ASSERT_TRUE(protocol->moveToThread(iThread::currentThread()));
}

TEST_F(OperationRegression, IoThreadTimeoutBeforeQueuedSendDispatch)
{
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    worker.start();

    iSharedDataPointer<iINCOperation> op;
    iSemaphore entered, ready, timedOut;
    ASSERT_TRUE(iObject::invokeMethod(&worker, &ProtocolEventLoopThread::setTimeoutWhenReady,
                                      &entered, &ready, &op, QueuedConnection));
    entered.acquire();

    // The worker is blocked, so sendMessageImpl() stays queued behind the setTimeout() call.
    iINCMessage req(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    op = protocol->sendMessage(req);
    ASSERT_TRUE(op);
    op->setFinishedCallback([](iINCOperation* completed, void* data) {
        EXPECT_EQ(iINCOperation::STATE_TIMEOUT, completed->getState());
        static_cast<iSemaphore*>(data)->release();
    }, &timedOut);
    ready.release();

    ASSERT_TRUE(timedOut.tryAcquire(1, 3000));
    EXPECT_EQ(1u, protocol->metrics().snapshot().operationsTimeout);

    op.reset();
    worker.exit();
    ASSERT_TRUE(worker.wait(3000));
    ASSERT_TRUE(device->moveToThread(iThread::currentThread()));
    ASSERT_TRUE(protocol->moveToThread(iThread::currentThread()));
}

TEST_F(OperationRegression, TimeoutCanBeExtendedAndShortened)
{
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    worker.start();

    iINCMessage req(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> op = protocol->sendMessage(req);
    ASSERT_TRUE(op);
    iSemaphore timedOut;
    op->setFinishedCallback([](iINCOperation* completed, void* data) {
        EXPECT_EQ(iINCOperation::STATE_TIMEOUT, completed->getState());
        static_cast<iSemaphore*>(data)->release();
    }, &timedOut);

    op->setTimeout(40);
    ASSERT_TRUE(iObject::invokeMethod(protocol, &iObject::thread, BlockingQueuedConnection));
    // Extend well past the initial 40ms deadline.
    op->setTimeout(400);
    ASSERT_TRUE(iObject::invokeMethod(protocol, &iObject::thread, BlockingQueuedConnection));
    EXPECT_FALSE(timedOut.tryAcquire(1, 90));
    EXPECT_EQ(iINCOperation::STATE_RUNNING, op->getState());

    // Shorten back down so it expires promptly.
    op->setTimeout(20);
    ASSERT_TRUE(timedOut.tryAcquire(1, 2000));
    EXPECT_EQ(iINCOperation::STATE_TIMEOUT, op->getState());

    op.reset();
    worker.exit();
    ASSERT_TRUE(worker.wait(3000));
    ASSERT_TRUE(device->moveToThread(iThread::currentThread()));
    ASSERT_TRUE(protocol->moveToThread(iThread::currentThread()));
}

TEST_F(OperationRegression, CancelBeforeTimeoutLeavesStaleTimerHarmless)
{
    iINCMessage req(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> op = protocol->sendMessage(req);
    ASSERT_TRUE(op);
    std::atomic<int> calls(0);
    op->setFinishedCallback([](iINCOperation* completed, void* data) {
        EXPECT_EQ(iINCOperation::STATE_CANCELLED, completed->getState());
        ++*static_cast<std::atomic<int>*>(data);
    }, &calls);

    op->setTimeout(15);
    op->cancel();
    // Handle cancellation before polling timers, independent of clock timing.
    iCoreApplication::dispatchPostedEvents(protocol, iEvent::MetaCall);
    EXPECT_EQ(1, calls.load());
    EXPECT_EQ(iINCOperation::STATE_CANCELLED, op->getState());

    // Poll past the original deadline without releasing the operation first.
    iThread::msleep(50);
    iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(1, calls.load());
    EXPECT_EQ(iINCOperation::STATE_CANCELLED, op->getState());
    EXPECT_EQ(0u, protocol->metrics().snapshot().operationsTimeout);
}

TEST_F(OperationRegression, TimeoutCallbackCanDeleteProtocol)
{
    iINCMessage req(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> op = protocol->sendMessage(req);
    ASSERT_TRUE(op);
    struct Context {
        iINCProtocol** protocolSlot;
        int calls;
    } ctx = { &protocol, 0 };
    op->setFinishedCallback([](iINCOperation* completed, void* data) {
        Context* c = static_cast<Context*>(data);
        EXPECT_EQ(iINCOperation::STATE_TIMEOUT, completed->getState());
        ++c->calls;
        iINCProtocol* target = *c->protocolSlot;
        *c->protocolSlot = nullptr;
        delete target;
    }, &ctx);

    op->setTimeout(10);
    for (int i = 0; i < 1000 && ctx.calls == 0; ++i) {
        if (iEventDispatcher::instance())
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
        iThread::msleep(1);
    }
    EXPECT_EQ(1, ctx.calls);
    EXPECT_EQ(nullptr, protocol);
    EXPECT_EQ(iINCOperation::STATE_TIMEOUT, op->getState());
    device = nullptr;
}

TEST_F(OperationRegression, ConcurrentSetTimeoutRacesProtocolDestruction)
{
    for (int round = 0; round < 50; ++round) {
        ProtocolEventLoopThread worker;
        MockINCDevice* localDev = new MockINCDevice();
        iINCProtocol* localProto = new iINCProtocol(localDev, false);
        ASSERT_TRUE(localDev->moveToThread(&worker));
        ASSERT_TRUE(localProto->moveToThread(&worker));
        worker.start();

        iINCMessage req(INC_MSG_METHOD_CALL, 1, localProto->nextSequence());
        iSharedDataPointer<iINCOperation> op = localProto->sendMessage(req);
        ASSERT_TRUE(op);
        ASSERT_TRUE(iObject::invokeMethod(localProto, &iObject::thread, BlockingQueuedConnection));

        std::atomic<bool> stop(false);
        std::atomic<bool> started(false);
        std::thread setter([&] {
            started.store(true);
            while (!stop.load())
                op->setTimeout(50);
        });
        while (!started.load())
            std::this_thread::yield();

        ASSERT_TRUE(iObject::invokeMethod(&worker, &iObject::thread, BlockingQueuedConnection));
        // Destroy protocol on its owning worker thread while setter hammers setTimeout().
        iSemaphore destroyed;
        ASSERT_TRUE(iObject::invokeMethod(&worker, &ProtocolEventLoopThread::destroyProtocol,
                                          localProto, &destroyed, QueuedConnection));
        ASSERT_TRUE(destroyed.tryAcquire(1, 3000));

        stop.store(true);
        setter.join();
        op.reset();
        worker.exit();
        ASSERT_TRUE(worker.wait(3000));
    }
}

TEST_F(OperationRegression, ProtocolDestructionReclaimsUnpublishedRequests)
{
    iSharedDataPointer<iMemPool> pool(iMemPool::create(
        "unpublished-reclaim", "unpublished-reclaim", MEMTYPE_SHARED_POSIX, 128 * 1024, false));
    ASSERT_TRUE(pool);
    protocol->enableMempool(pool);
    iMemBlock* block1 = iMemBlock::new4Pool(pool.data(), 64, 1);
    iMemBlock* block2 = iMemBlock::new4Pool(pool.data(), 64, 1);
    ASSERT_NE(nullptr, block1);
    ASSERT_NE(nullptr, block2);
    iByteArray::DataPointer storage1(static_cast<iTypedArrayData<char>*>(block1),
                                    static_cast<char*>(block1->data().value()), 64);
    iByteArray::DataPointer storage2(static_cast<iTypedArrayData<char>*>(block2),
                                    static_cast<char*>(block2->data().value()), 64);
    const iByteArray data1(storage1);
    const iByteArray data2(storage2);

    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    worker.start();

    iSemaphore entered, release, destroyed;
    ASSERT_TRUE(iObject::invokeMethod(&worker, &ProtocolEventLoopThread::holdAndDestroyProtocol,
                                      protocol, &entered, &release, &destroyed, QueuedConnection));
    ASSERT_TRUE(entered.tryAcquire(1, 3000));

    // Request 1: caller drops its reference while sendMessageImpl() is still queued;
    // protocol destruction drops the queued event's sole reference and reclaims immediately.
    do {
        iSharedDataPointer<iINCOperation> transientOp = protocol->sendBinaryData(1, true, 0, data1);
        ASSERT_TRUE(transientOp);
    } while (false);

    // Request 2: caller keeps its reference across protocol destruction, which must
    // complete the queued operation and reclaim its SHM lease immediately.
    iSharedDataPointer<iINCOperation> retainedOp = protocol->sendBinaryData(1, true, 0, data2);
    ASSERT_TRUE(retainedOp);
    EXPECT_EQ(2, pool->getStat().nExported);

    protocol = nullptr;
    device = nullptr;
    release.release();
    ASSERT_TRUE(destroyed.tryAcquire(1, 3000));

    EXPECT_EQ(iINCOperation::STATE_FAILED, retainedOp->getState());
    EXPECT_EQ(INC_ERROR_DISCONNECTED, retainedOp->errorCode());
    EXPECT_EQ(0, pool->getStat().nExported);
    retainedOp.reset();

    worker.exit();
    ASSERT_TRUE(worker.wait(3000));
}

TEST_F(OperationRegression, CancelStopsArmedTimer)
{
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    worker.start();

    iINCMessage req(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> op = protocol->sendMessage(req);
    ASSERT_TRUE(op);
    op->setTimeout(60000);
    int timerCount = -1;
    ASSERT_TRUE(iObject::invokeMethod(&worker, &ProtocolEventLoopThread::countTimers,
                                      static_cast<iObject*>(protocol), &timerCount,
                                      BlockingQueuedConnection));
    EXPECT_EQ(1, timerCount);

    // Cancelling stops the protocol timer without needing releaseOperation().
    op->cancel();
    ASSERT_TRUE(iObject::invokeMethod(&worker, &ProtocolEventLoopThread::countTimers,
                                      static_cast<iObject*>(protocol), &timerCount,
                                      BlockingQueuedConnection));
    EXPECT_EQ(0, timerCount);

    op.reset();
    worker.exit();
    ASSERT_TRUE(worker.wait(3000));
    ASSERT_TRUE(device->moveToThread(iThread::currentThread()));
    ASSERT_TRUE(protocol->moveToThread(iThread::currentThread()));

    // Same-thread cancel also waits until its queued request is handled.
    iINCMessage localReq(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> localOp = protocol->sendMessage(localReq);
    ASSERT_TRUE(localOp);
    localOp->setTimeout(60000);
    iEventDispatcher_generic* dispatcher = static_cast<iEventDispatcher_generic*>(iEventDispatcher::instance());
    ASSERT_NE(nullptr, dispatcher);
    EXPECT_EQ(1u, dispatcher->registeredTimers(protocol).size());
    localOp->cancel();
    EXPECT_EQ(iINCOperation::STATE_RUNNING, localOp->getState());
    EXPECT_EQ(1u, dispatcher->registeredTimers(protocol).size());
    iCoreApplication::dispatchPostedEvents(protocol, iEvent::MetaCall);
    EXPECT_EQ(iINCOperation::STATE_CANCELLED, localOp->getState());
    EXPECT_EQ(0u, dispatcher->registeredTimers(protocol).size());
}

TEST_F(OperationRegression, SameTimeoutDoesNotRearmTimer)
{
    iEventDispatcher_generic* dispatcher = static_cast<iEventDispatcher_generic*>(iEventDispatcher::instance());
    ASSERT_NE(nullptr, dispatcher);

    iINCMessage req(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> op = protocol->sendMessage(req);
    ASSERT_TRUE(op);
    op->setTimeout(5000);

    std::list<iTimerInfoList::TimerInfo> timers = dispatcher->registeredTimers(protocol);
    ASSERT_EQ(1u, timers.size());
    const int timerId = timers.front().id;
    const xint64 beforeNs = dispatcher->remainingTimeNSecs(timerId);
    ASSERT_GT(beforeNs, 0);

    iThread::msleep(25);
    op->setTimeout(5000);

    timers = dispatcher->registeredTimers(protocol);
    ASSERT_EQ(1u, timers.size());
    EXPECT_EQ(timerId, timers.front().id);
    const xint64 afterSameNs = dispatcher->remainingTimeNSecs(timerId);
    EXPECT_LT(afterSameNs, beforeNs);

    // Changing the timeout value re-arms with the new interval.
    op->setTimeout(6000);
    timers = dispatcher->registeredTimers(protocol);
    ASSERT_EQ(1u, timers.size());
    EXPECT_EQ(6000LL * 1000 * 1000, timers.front().interval);
    EXPECT_GT(dispatcher->remainingTimeNSecs(timers.front().id), 5000LL * 1000 * 1000);
    op->cancel();
}

class FrameTestServer : public iINCServer
{
public:
    using iINCServer::acquireBuffer;
    using iINCServer::broadcastEvent;
    using iINCServer::sendBinaryData;
    FrameTestServer() : iINCServer(iString("FrameTest")), accepted(nullptr), closed(0), notified(0), destroyed(0), notifiedId(0) {
        connect(this, &iINCServer::clientConnected, this, &FrameTestServer::onConnected);
        connect(this, &iINCServer::clientDisconnected, this, &FrameTestServer::onDisconnected);
    }
    void onConnected(iINCConnection* connection) {
        accepted = connection;
        connect(connection, &iObject::destroyed, this, &FrameTestServer::onDestroyed, DirectConnection);
    }
    void onDisconnected(iINCConnection* connection) { notifiedId = connection->connectionId(); ++notified; }
    void onDestroyed(iObject*) { ++destroyed; }
    iThread* worker() const { return ioThread(); }
    iINCConnection* accepted;
    std::atomic<int> closed, notified, destroyed;
    xuint32 notifiedId;
    xint32 binaryResult = -1;
    int shutdownWriter = -1;
    iByteArray received;
protected:
    void onConnectionClosed(iINCConnection*) override { ++closed; }
    void handleMethod(iINCConnection*, xuint32, const iString&, xuint16, const iByteArray&) override {}
    void handleBinaryData(iINCConnection* connection, xuint32 channel, xuint32 sequence,
                          bool broadcast, xint64, const iByteArray& data) override {
        // A copy, so the test does not keep the client's shared block from its pool
        received = iByteArray(data.constData(), data.size());
        if (shutdownWriter >= 0) ::shutdown(shutdownWriter, SHUT_WR);
        sendBinaryReply(connection, channel, sequence, broadcast, binaryResult);
    }
};

TEST(SharedMemoryRegression, ServerRecoversFromGlobalPoolCreationFailure)
{
    FrameTestServer server;
    iINCServerConfig config;
    config.setEnableIOThread(false);
    config.setDisableSharedMemory(false);
    config.setSharedMemoryType(MEMTYPE_SHARED_POSIX);
    server.setConfig(config);
    const iString url = iString::asprintf("unix:///tmp/ix-pool-failure-%d.sock", static_cast<int>(getpid()));
    struct rlimit original;
    ASSERT_EQ(0, ::getrlimit(RLIMIT_NOFILE, &original));
    struct rlimit blocked = original;
    blocked.rlim_cur = 0;
    ASSERT_EQ(0, ::setrlimit(RLIMIT_NOFILE, &blocked));
    const int result = server.listenOn(url);
    const int restored = ::setrlimit(RLIMIT_NOFILE, &original);
    ASSERT_EQ(0, restored);
    EXPECT_NE(INC_OK, result);
    EXPECT_TRUE(server.acquireBuffer(16).isNull());
    config.setDisableSharedMemory(true);
    server.setConfig(config);
    ASSERT_EQ(INC_OK, server.listenOn(url));
    server.close();
}

TEST(SharedMemoryRegression, GlobalPoolFollowsListeningSession)
{
    FrameTestServer server;
    iINCServerConfig config;
    config.setEnableIOThread(false);
    config.setDisableSharedMemory(false);
    config.setSharedMemoryType(MEMTYPE_SHARED_POSIX);
    server.setConfig(config);
    const iString url = iString::asprintf("unix:///tmp/ix-pool-session-%d.sock", static_cast<int>(getpid()));
    ASSERT_EQ(INC_OK, server.listenOn(url));
    iByteArray held = server.acquireBuffer(16);
    ASSERT_FALSE(held.isNull());
    std::memset(held.data(), 'x', 16);
    server.close();

    // A buffer handed out earlier keeps its pool alive; the server itself no longer offers one.
    EXPECT_TRUE(server.acquireBuffer(16).isNull());
    EXPECT_EQ(iByteArray(16, 'x'), held);

    config.setDisableSharedMemory(true);
    server.setConfig(config);
    ASSERT_EQ(INC_OK, server.listenOn(url));
    EXPECT_TRUE(server.acquireBuffer(16).isNull());
    server.close();
    iCoreApplication::dispatchPostedEvents(nullptr, iEvent::DeferredDelete);
}

TEST(SharedMemoryRegression, AcquiredBufferIsTerminatedOnAReusedSlot)
{
    iSharedDataPointer<iMemPool> pool(iMemPool::create(
        "terminated-buffer", "terminated-buffer", MEMTYPE_PRIVATE, 128 * 1024, false));
    ASSERT_TRUE(pool);
    // Fill a slot past the size asked for next, then hand it back for reuse
    {
        iByteArray used = iINCProtocol::acquireBuffer(pool.data(), 64);
        ASSERT_FALSE(used.isNull());
        std::memset(used.data(), 'x', 64);
    }

    const iByteArray buffer = iINCProtocol::acquireBuffer(pool.data(), 16);
    ASSERT_FALSE(buffer.isNull());
    EXPECT_EQ('\0', buffer.constData()[16]);
}

class ConnectionRegression : public ::testing::Test {
protected:
    FrameTestServer server;
    int descriptor = -1;
    iByteArray socketName;
    virtual bool threaded() const { return false; }
    virtual void configureServer(iINCServerConfig&) {}
    void SetUp() override {
        static int serial = 0;
        socketName = iString::asprintf("/tmp/ix-frame-%d-%d.sock", static_cast<int>(getpid()), ++serial).toUtf8();
        iINCServerConfig config;
        config.setEnableIOThread(threaded());
        config.setDisableSharedMemory(true);
        configureServer(config);
        server.setConfig(config);
        ASSERT_EQ(0, server.listenOn(iString("unix://") + iString::fromUtf8(socketName)));
        descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
        ASSERT_GE(descriptor, 0);
        sockaddr_un address = {};
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, socketName.constData(), sizeof(address.sun_path) - 1);
        ASSERT_EQ(0, ::connect(descriptor, reinterpret_cast<sockaddr*>(&address), sizeof(address)));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!server.accepted && std::chrono::steady_clock::now() < deadline)
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
        ASSERT_NE(nullptr, server.accepted);
    }
    void TearDown() override {
        if (descriptor >= 0) ::close(descriptor);
        server.close();
        iCoreApplication::dispatchPostedEvents(nullptr, iEvent::DeferredDelete);
        ::unlink(socketName.constData());
    }
    void sendFrame(const iINCMessage& message, int fd = -1) {
        const iINCMessageHeader header = message.header();
        iByteArray wire(reinterpret_cast<const char*>(&header), sizeof(header));
        wire.append(message.payload().data());
        ASSERT_EQ(wire.size(), ::send(fd < 0 ? descriptor : fd, wire.constData(), wire.size(), 0));
    }
    iByteArray receiveFrame(int fd = -1) {
        char buffer[1024];
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
            const ssize_t size = ::recv(fd < 0 ? descriptor : fd, buffer, sizeof(buffer), MSG_DONTWAIT);
            if (size > 0) return iByteArray(buffer, size);
        }
        return iByteArray();
    }
};

class RouterBinaryRegression : public ConnectionRegression {
protected:
    std::unique_ptr<iINCRouter> router;
    iByteArray routerPath;
    iINCConnection* downstream = nullptr;
    void SetUp() override {
        ConnectionRegression::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        ::close(descriptor);
        descriptor = -1;
        router.reset(new iINCRouter(iString("BinaryRouter")));
        iObject::connect(router.get(), &iINCServer::clientConnected, router.get(),
                         [this](iINCConnection* connection) { downstream = connection; });
        iINCServerConfig config;
        config.setEnableIOThread(false);
        config.setDisableSharedMemory(true);
        router->setConfig(config);
        router->addRoute(iString(".*"), iString("unix://") + iString::fromUtf8(socketName));
        routerPath = socketName + "-router";
        ASSERT_EQ(INC_OK, router->listenOn(iString("unix://") + iString::fromUtf8(routerPath)));
        descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
        ASSERT_GE(descriptor, 0);
        sockaddr_un address = {};
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, routerPath.constData(), sizeof(address.sun_path) - 1);
        ASSERT_EQ(0, ::connect(descriptor, reinterpret_cast<sockaddr*>(&address), sizeof(address)));
        iINCHandshake client(iINCHandshake::ROLE_CLIENT);
        iINCHandshakeData data = client.localData();
        data.protocolVersion = 1;
        data.nodeName = "BinaryClient";
        client.setLocalData(data);
        iINCMessage handshake(INC_MSG_HANDSHAKE, 0, 1);
        handshake.payload().setData(client.start());
        sendFrame(handshake);
        ASSERT_GE(receiveFrame().size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    }
    void TearDown() override {
        if (router) router->close();
        router.reset();
        ConnectionRegression::TearDown();
    }
    void openChannel(xuint32& channel) {
        iINCMessage request(INC_MSG_STREAM_OPEN, 0, 2);
        request.payload().putString(iString("BinaryChannel"));
        request.payload().putUint32(iINCChannel::MODE_WRITE);
        request.payload().putBool(false);
        sendFrame(request);
        const iByteArray wire = receiveFrame();
        ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
        iINCTagStruct result;
        result.setData(wire.mid(sizeof(iINCMessageHeader)));
        ASSERT_TRUE(result.getUint32(channel));
        ASSERT_NE(0u, channel);
    }
    void sendBinary(xuint32 channel) {
        iINCMessage request(INC_MSG_BINARY_DATA, channel, 3);
        request.payload().putInt64(0);
        request.payload().putBytes(iByteArray("payload"));
        sendFrame(request);
    }
    void expectWritten(xint32 expected) {
        const iByteArray wire = receiveFrame();
        ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
        iINCMessage reply(INC_MSG_INVALID, 0, 0);
        const xint32 payload = reply.parseHeader(iByteArrayView(wire.constData(), sizeof(iINCMessageHeader)));
        ASSERT_GE(payload, 0);
        EXPECT_EQ(INC_MSG_BINARY_DATA_ACK, reply.type());
        EXPECT_EQ(3u, reply.sequenceNumber());
        EXPECT_EQ(static_cast<xsizetype>(sizeof(iINCMessageHeader)) + payload, wire.size());
        iINCTagStruct result;
        result.setData(wire.mid(sizeof(iINCMessageHeader)));
        xint32 written = 0;
        ASSERT_TRUE(result.getInt32(written));
        EXPECT_EQ(expected, written);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        while (std::chrono::steady_clock::now() < deadline)
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
        char extra = 0;
        EXPECT_GT(0, ::recv(descriptor, &extra, 1, MSG_DONTWAIT));
    }
};

TEST_F(RouterBinaryRegression, PreservesNegativeAck)
{
    sendBinary(77);
    expectWritten(-1);
}

TEST_F(RouterBinaryRegression, ReliableUpstreamAckReachesServer)
{
    ASSERT_NE(nullptr, server.accepted);
    iINCProtocol* protocol = nullptr;
    for (iObject* child : server.accepted->children()) {
        if (std::strcmp(child->metaObject()->className(), "iINCProtocol") == 0) {
            protocol = static_cast<iINCProtocol*>(child);
            break;
        }
    }
    ASSERT_NE(nullptr, protocol);
    iINCMessage message(INC_MSG_BINARY_DATA, 77, 2000);
    message.payload().putInt64(0);
    message.payload().putBytes(iByteArray("payload"));
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(message);
    ASSERT_TRUE(operation);
    const iByteArray wire = receiveFrame();
    ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    iINCMessage received(INC_MSG_INVALID, 0, 0);
    ASSERT_GE(received.parseHeader(iByteArrayView(wire.constData(), sizeof(iINCMessageHeader))), 0);
    ASSERT_EQ(INC_MSG_BINARY_DATA, received.type());
    ASSERT_EQ(2000u, received.sequenceNumber());
    iINCMessage ack(INC_MSG_BINARY_DATA_ACK, received.channelID(), received.sequenceNumber());
    ack.payload().putInt32(7);
    sendFrame(ack);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (operation->getState() == iINCOperation::STATE_RUNNING
           && std::chrono::steady_clock::now() < deadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(iINCOperation::STATE_DONE, operation->getState());
    xint32 written = 0;
    iINCTagStruct result = operation->resultData();
    ASSERT_TRUE(result.getInt32(written));
    EXPECT_EQ(7, written);
}

TEST_F(RouterBinaryRegression, PreservesShortWriteAck)
{
    xuint32 channel = 0;
    openChannel(channel);
    ASSERT_FALSE(HasFatalFailure());
    server.binaryResult = 2;
    sendBinary(channel);
    expectWritten(2);
}

TEST_F(RouterBinaryRegression, DownstreamQueueFullDoesNotAcknowledgeSuccess)
{
    ASSERT_NE(nullptr, downstream);
    ASSERT_NE(nullptr, server.accepted);
    const auto findProtocol = [](iINCConnection* connection) -> iINCProtocol* {
        for (iObject* child : connection->children()) {
            iINCProtocol* protocol = iobject_cast<iINCProtocol*>(child);
            if (protocol) return protocol;
        }
        return nullptr;
    };
    iINCProtocol* downstreamProtocol = findProtocol(downstream);
    iINCProtocol* upstreamProtocol = findProtocol(server.accepted);
    ASSERT_NE(nullptr, downstreamProtocol);
    ASSERT_NE(nullptr, upstreamProtocol);
    const xuint32 connectionId = downstream->connectionId();
    iINCMessage queued(INC_MSG_METHOD_CALL, 0, 0);
    queued.payload().putBytes(iByteArray(iINCMessageHeader::MAX_MESSAGE_SIZE / 2, 'Q'));
    bool queueFull = false;
    for (xuint32 sequence = 1000; sequence < 1256; ++sequence) {
        queued.setSequenceNumber(sequence);
        iSharedDataPointer<iINCOperation> operation = downstreamProtocol->sendMessage(queued);
        ASSERT_TRUE(operation);
        if (operation->getState() == iINCOperation::STATE_FAILED) {
            ASSERT_EQ(INC_ERROR_QUEUE_FULL, operation->errorCode());
            queueFull = true;
            break;
        }
    }
    ASSERT_TRUE(queueFull);
    ASSERT_EQ(downstream, router->connection(connectionId));

    iINCMessage message(INC_MSG_BINARY_DATA, 77, 2000);
    message.payload().putInt64(0);
    message.payload().putBytes(iByteArray("payload"));
    iSharedDataPointer<iINCOperation> upstream = upstreamProtocol->sendMessage(message);
    ASSERT_TRUE(upstream);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (upstream->getState() == iINCOperation::STATE_RUNNING
           && std::chrono::steady_clock::now() < deadline) {
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
        iCoreApplication::dispatchPostedEvents(nullptr, iEvent::DeferredDelete);
    }

    EXPECT_EQ(iINCOperation::STATE_FAILED, upstream->getState());
    EXPECT_EQ(INC_ERROR_DISCONNECTED, upstream->errorCode());
    EXPECT_EQ(nullptr, router->connection(connectionId));
}

TEST_F(RouterBinaryRegression, DownstreamAckFailureCanDestroyBridge)
{
    xuint32 channel = 0;
    openChannel(channel);
    ASSERT_FALSE(HasFatalFailure());
    server.binaryResult = 7;
    for (int candidate = 0; candidate < 1024; ++candidate) {
        sockaddr_un local = {};
        sockaddr_un peer = {};
        socklen_t localSize = sizeof(local);
        socklen_t peerSize = sizeof(peer);
        if (::getsockname(candidate, reinterpret_cast<sockaddr*>(&local), &localSize) == 0
            && local.sun_family == AF_UNIX
            && std::strcmp(local.sun_path, routerPath.constData()) == 0
            && ::getpeername(candidate, reinterpret_cast<sockaddr*>(&peer), &peerSize) == 0) {
            server.shutdownWriter = candidate;
            break;
        }
    }
    ASSERT_GE(server.shutdownWriter, 0);
    bool disconnected = false;
    iObject::connect(router.get(), &iINCServer::clientDisconnected, router.get(),
                     [&disconnected](iINCConnection*) { disconnected = true; });
    sendBinary(channel);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!disconnected && std::chrono::steady_clock::now() < deadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    EXPECT_TRUE(disconnected);
}

TEST_F(RouterBinaryRegression, HandshakeAckWriteFailureRemovesBridge)
{
    const auto routerSideSockets = [this]() {
        std::vector<int> sockets;
        for (int candidate = 0; candidate < 1024; ++candidate) {
            sockaddr_un local = {};
            sockaddr_un peer = {};
            socklen_t localSize = sizeof(local);
            socklen_t peerSize = sizeof(peer);
            if (::getsockname(candidate, reinterpret_cast<sockaddr*>(&local), &localSize) == 0
                && local.sun_family == AF_UNIX
                && std::strcmp(local.sun_path, routerPath.constData()) == 0
                && ::getpeername(candidate, reinterpret_cast<sockaddr*>(&peer), &peerSize) == 0)
                sockets.push_back(candidate);
        }
        return sockets;
    };
    const std::vector<int> existing = routerSideSockets();
    iObject scope;
    int broken = -1;
    // The router dials upstream only after taking the new client's handshake, so breaking that
    // client's router-side writer here makes forwarding the upstream ACK fail.
    iObject::connect(&server, &iINCServer::clientConnected, &scope, [&](iINCConnection*) {
        for (int fd : routerSideSockets()) {
            if (broken < 0 && std::find(existing.begin(), existing.end(), fd) == existing.end()) {
                broken = fd;
                ::shutdown(fd, SHUT_WR);
            }
        }
    });
    bool disconnected = false;
    iObject::connect(router.get(), &iINCServer::clientDisconnected, &scope,
                     [&disconnected](iINCConnection*) { disconnected = true; });

    const int late = ::socket(AF_UNIX, SOCK_STREAM, 0);
    ASSERT_GE(late, 0);
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, routerPath.constData(), sizeof(address.sun_path) - 1);
    ASSERT_EQ(0, ::connect(late, reinterpret_cast<sockaddr*>(&address), sizeof(address)));
    iINCHandshake client(iINCHandshake::ROLE_CLIENT);
    iINCHandshakeData data = client.localData();
    data.protocolVersion = 1;
    data.nodeName = "LateClient";
    client.setLocalData(data);
    iINCMessage handshake(INC_MSG_HANDSHAKE, 0, 1);
    handshake.payload().setData(client.start());
    sendFrame(handshake, late);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!disconnected && std::chrono::steady_clock::now() < deadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    ::close(late);
    EXPECT_GE(broken, 0);
    EXPECT_TRUE(disconnected);
}

TEST_F(ConnectionRegression, BroadcastSkipsSubscriberClosedBySendFailure)
{
    const auto subscribe = [this](int fd) {
        iINCHandshake handshake(iINCHandshake::ROLE_CLIENT);
        iINCHandshakeData data = handshake.localData();
        data.protocolVersion = 1;
        data.nodeName = "Subscriber";
        handshake.setLocalData(data);
        iINCMessage hello(INC_MSG_HANDSHAKE, 0, 1);
        hello.payload().setData(handshake.start());
        sendFrame(hello, fd);
        ASSERT_GE(receiveFrame(fd).size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
        iINCMessage request(INC_MSG_SUBSCRIBE, 0, 2);
        request.payload().putString(iString("ix.broadcast"));
        sendFrame(request, fd);
        ASSERT_GE(receiveFrame(fd).size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    };
    subscribe(descriptor);
    ASSERT_FALSE(HasFatalFailure());

    iINCConnection* live = server.accepted;
    const int dead = ::socket(AF_UNIX, SOCK_STREAM, 0);
    ASSERT_GE(dead, 0);
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, socketName.constData(), sizeof(address.sun_path) - 1);
    ASSERT_EQ(0, ::connect(dead, reinterpret_cast<sockaddr*>(&address), sizeof(address)));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (server.accepted == live && std::chrono::steady_clock::now() < deadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    ASSERT_NE(live, server.accepted);
    subscribe(dead);
    ::close(dead);
    ASSERT_FALSE(HasFatalFailure());

    // Sending to the closed peer fails inside the broadcast and erases that connection.
    server.broadcastEvent(iString("ix.broadcast"), 1, iByteArray("payload"));
    EXPECT_EQ(1, server.closed.load());
    const iByteArray wire = receiveFrame();
    ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    iINCMessage event(INC_MSG_INVALID, 0, 0);
    ASSERT_GE(event.parseHeader(iByteArrayView(wire.constData(), sizeof(iINCMessageHeader))), 0);
    EXPECT_EQ(INC_MSG_EVENT, event.type());
}

class ThreadedConnectionRegression : public ConnectionRegression {
protected:
    bool threaded() const override { return true; }
};

class HandshakeRegression : public ConnectionRegression {
protected:
    void configureServer(iINCServerConfig& config) override {
        config.setVersionPolicy(iINCServerConfig::Strict);
        config.setProtocolVersionRange(2, 1, 3);
    }
};

TEST_F(HandshakeRegression, RealServerRejectsDifferentVersionUnderStrictPolicy)
{
    iINCHandshake client(iINCHandshake::ROLE_CLIENT);
    iINCHandshakeData data;
    data.nodeName = "Client";
    data.protocolVersion = 1;
    client.setLocalData(data);
    iINCMessage message(INC_MSG_HANDSHAKE, 0, 1);
    message.payload().setData(client.start());
    sendFrame(message);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (server.closed.load() == 0 && std::chrono::steady_clock::now() < deadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(1, server.closed.load());
}

TEST_F(HandshakeRegression, RealClientAppliesRemoteVersionRange)
{
    iINCContext client(iString("Client"));
    iINCContextConfig config;
    config.setEnableIOThread(false);
    config.setDisableSharedMemory(true);
    config.setProtocolVersionRange(2, 3, 3);
    config.setMaxReconnectAttempts(0);
    client.setConfig(config);
    ASSERT_EQ(0, client.connectTo(iString("unix://") + iString::fromUtf8(socketName)));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (client.state() != iINCContext::STATE_FAILED && client.state() != iINCContext::STATE_CONNECTED
            && std::chrono::steady_clock::now() < deadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(iINCContext::STATE_FAILED, client.state());
    client.close();
}

TEST_F(ThreadedConnectionRegression, NotificationPinsConnectionWhileOwnerLoopIsStopped)
{
    const xuint32 connectionId = server.accepted->connectionId();
    ::close(descriptor);
    descriptor = -1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (server.closed.load() == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    ASSERT_EQ(1, server.closed.load());
    ASSERT_TRUE(iObject::invokeMethod(server.worker(), &iObject::thread, BlockingQueuedConnection));
    EXPECT_EQ(0, server.destroyed.load());
    EXPECT_EQ(0, server.notified.load());
    iCoreApplication::dispatchPostedEvents(nullptr, 0);
    EXPECT_EQ(1, server.notified.load());
    EXPECT_EQ(connectionId, server.notifiedId);
}

TEST_F(ThreadedConnectionRegression, ConnectionsAreReadOnTheIOThread)
{
    EXPECT_EQ(nullptr, server.connection(server.accepted->connectionId()));
    EXPECT_TRUE(server.dumpMetrics(true).contains(iLatin1StringView("connections=1")));
}

TEST_F(ConnectionRegression, MetricsFromAnotherThreadAreCollectedOnServerThread)
{
    std::atomic<bool> done(false);
    iString metrics;
    std::thread reader([&]() {
        metrics = server.dumpMetrics(true);
        done.store(true);
    });
    // Without an IO thread the connections belong to this thread, whose loop is not running yet.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(done.load());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!done.load() && std::chrono::steady_clock::now() < deadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    reader.join();
    EXPECT_TRUE(metrics.contains(iLatin1StringView("connections=1")));
}

TEST_F(ThreadedConnectionRegression, SendBinaryDataRacesChannelTeardown)
{
    iINCHandshake handshake(iINCHandshake::ROLE_CLIENT);
    iINCHandshakeData data = handshake.localData();
    data.protocolVersion = 1;
    data.nodeName = "Racer";
    handshake.setLocalData(data);
    iINCMessage hello(INC_MSG_HANDSHAKE, 0, 1);
    hello.payload().setData(handshake.start());
    sendFrame(hello);
    ASSERT_GE(receiveFrame().size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    iINCMessage request(INC_MSG_STREAM_OPEN, 0, 2);
    request.payload().putString(iString("RaceChannel"));
    request.payload().putUint32(iINCChannel::MODE_READ);
    request.payload().putBool(false);
    sendFrame(request);
    const iByteArray wire = receiveFrame();
    ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    iINCTagStruct result;
    result.setData(wire.mid(sizeof(iINCMessageHeader)));
    xuint32 channel = 0;
    ASSERT_TRUE(result.getUint32(channel));

    // The IO thread destroys the channel on disconnect while this thread is still sending on it.
    iINCConnection* connection = server.accepted;
    std::thread sender([&]() {
        for (int round = 0; round < 20000; ++round)
            server.sendBinaryData(connection, channel, 0, iByteArray("x"));
    });
    ::close(descriptor);
    descriptor = -1;
    sender.join();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (server.closed.load() == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    EXPECT_EQ(1, server.closed.load());
}

TEST_F(ConnectionRegression, FramesOnlyGoToChannelsTheClientReads)
{
    iINCHandshake handshake(iINCHandshake::ROLE_CLIENT);
    iINCHandshakeData data = handshake.localData();
    data.protocolVersion = 1;
    data.nodeName = "Writer";
    handshake.setLocalData(data);
    iINCMessage hello(INC_MSG_HANDSHAKE, 0, 1);
    hello.payload().setData(handshake.start());
    sendFrame(hello);
    ASSERT_GE(receiveFrame().size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    iINCMessage request(INC_MSG_STREAM_OPEN, 0, 2);
    request.payload().putString(iString("WriteOnly"));
    request.payload().putUint32(iINCChannel::MODE_WRITE);
    request.payload().putBool(false);
    sendFrame(request);
    iByteArray wire = receiveFrame();
    ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    iINCTagStruct result;
    result.setData(wire.mid(sizeof(iINCMessageHeader)));
    xuint32 channel = 0;
    ASSERT_TRUE(result.getUint32(channel));

    // Neither a stream the client only writes to nor a stream that does not exist takes data
    server.sendBinaryData(server.accepted, channel, 0, iByteArray("pushed"));
    server.sendBinaryData(server.accepted, channel + 1000, 0, iByteArray("nowhere"));

    // The pong is the first frame back, so nothing was queued ahead of it
    sendFrame(iINCMessage(INC_MSG_PING, 0, 3));
    wire = receiveFrame();
    ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    iINCMessage reply(INC_MSG_INVALID, 0, 0);
    ASSERT_GE(reply.parseHeader(iByteArrayView(wire.constData(), sizeof(iINCMessageHeader))), 0);
    EXPECT_EQ(INC_MSG_PONG, reply.type());
}

TEST_F(ConnectionRegression, UnknownChannelHandlesAckAndNoAckFrames)
{
    iINCMessage message(INC_MSG_BINARY_DATA, 77, 12);
    message.setFlags(INC_MSG_FLAG_NOACK);
    message.payload().putInt64(0);
    message.payload().putBytes(iByteArray("payload"));
    sendFrame(message);
    message.setFlags(INC_MSG_FLAG_NONE);
    sendFrame(message);
    iByteArray wire = receiveFrame();
    ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    iINCMessage reply(INC_MSG_INVALID, 0, 0);
    const int length = reply.parseHeader(iByteArrayView(wire.constData(), sizeof(iINCMessageHeader)));
    ASSERT_GE(length, 0);
    EXPECT_EQ(static_cast<xsizetype>(sizeof(iINCMessageHeader)) + length, wire.size());
    EXPECT_EQ(INC_MSG_BINARY_DATA_ACK, reply.type());
    EXPECT_EQ(77u, reply.channelID());
}

TEST_F(ConnectionRegression, EventNotificationIsMarkedNoAck)
{
    server.accepted->sendEvent(iString("test.event"), 1, iByteArray("payload"));
    iByteArray wire = receiveFrame();
    ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    ASSERT_GE(message.parseHeader(iByteArrayView(wire.constData(), sizeof(iINCMessageHeader))), 0);
    EXPECT_EQ(INC_MSG_EVENT, message.type());
    EXPECT_NE(0, message.flags() & INC_MSG_FLAG_NOACK);
}

TEST_F(ConnectionRegression, DeletingAttachedStreamDropsInFlightData)
{
    iINCContext client(iString("StreamLifetimeClient"));
    iINCContextConfig config;
    config.setEnableIOThread(false);
    config.setDisableSharedMemory(true);
    config.setMaxReconnectAttempts(0);
    client.setConfig(config);
    ASSERT_EQ(0, client.connectTo(iString("unix://") + iString::fromUtf8(socketName)));
    const auto connectDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (client.state() != iINCContext::STATE_CONNECTED && std::chrono::steady_clock::now() < connectDeadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    ASSERT_EQ(iINCContext::STATE_CONNECTED, client.state());

    std::unique_ptr<iINCStream> stream(new iINCStream(iString("LifetimeStream"), &client));
    ASSERT_TRUE(stream->attach(iINCStream::MODE_READ));
    const auto attachDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (stream->state() != iINCStream::STATE_ATTACHED && std::chrono::steady_clock::now() < attachDeadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    ASSERT_EQ(iINCStream::STATE_ATTACHED, stream->state());
    const xuint32 channel = stream->channelId();
    stream.reset();
    server.sendBinaryData(server.accepted, channel, 0, iByteArray("in-flight frame"));

    iSharedDataPointer<iINCOperation> ping = client.pingpong();
    ASSERT_TRUE(ping);
    const auto pingDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (ping->getState() == iINCOperation::STATE_RUNNING && std::chrono::steady_clock::now() < pingDeadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(iINCOperation::STATE_DONE, ping->getState());
    EXPECT_EQ(iINCContext::STATE_CONNECTED, client.state());
    client.close();
}

class SharedMemoryNegotiationRegression : public ConnectionRegression {
protected:
    void configureServer(iINCServerConfig& config) override {
        config.setDisableSharedMemory(false);
        config.setSharedMemoryType(MEMTYPE_SHARED_POSIX | MEMTYPE_PRIVATE);
    }
};

TEST_F(SharedMemoryNegotiationRegression, PrivateOnlyClientFallsBackToCopy)
{
    iINCContext client(iString("PrivateOnlyClient"));
    iINCContextConfig config;
    config.setEnableIOThread(false);
    config.setSharedMemoryType(MEMTYPE_PRIVATE);
    config.setMaxReconnectAttempts(0);
    client.setConfig(config);
    ASSERT_EQ(0, client.connectTo(iString("unix://") + iString::fromUtf8(socketName)));
    const auto connectDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (client.state() != iINCContext::STATE_CONNECTED && std::chrono::steady_clock::now() < connectDeadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    ASSERT_EQ(iINCContext::STATE_CONNECTED, client.state());

    iINCStream stream(iString("PrivateOnlyStream"), &client);
    ASSERT_TRUE(stream.attach(iINCStream::MODE_WRITE));
    const auto attachDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (stream.state() != iINCStream::STATE_ATTACHED && std::chrono::steady_clock::now() < attachDeadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    ASSERT_EQ(iINCStream::STATE_ATTACHED, stream.state());

    iSharedDataPointer<iINCOperation> ping = client.pingpong();
    ASSERT_TRUE(ping);
    const auto pingDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (ping->getState() == iINCOperation::STATE_RUNNING && std::chrono::steady_clock::now() < pingDeadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(iINCOperation::STATE_DONE, ping->getState());
    client.close();
}

TEST_F(SharedMemoryNegotiationRegression, ImmediateShmFramesAfterOpenAckAreDelivered)
{
    iINCContext client(iString("StartupClient"));
    iINCContextConfig config;
    config.setEnableIOThread(true);
    config.setSharedMemoryType(MEMTYPE_SHARED_POSIX);
    config.setMaxReconnectAttempts(0);
    client.setConfig(config);
    ASSERT_EQ(INC_OK, client.connectTo(iString("unix://") + iString::fromUtf8(socketName)));
    const auto connectDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (client.state() != iINCContext::STATE_CONNECTED && std::chrono::steady_clock::now() < connectDeadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    ASSERT_EQ(iINCContext::STATE_CONNECTED, client.state());

    const iByteArray payload("ready", 5);
    const int frameCount = 32;
    int received = 0;
    const xintptr receiverThread = iThread::currentThreadHd();
    std::vector<iSharedDataPointer<iINCOperation> > sent;
    iINCStream stream(iString("StartupStream"), &client);
    ASSERT_TRUE(iObject::connect(&stream, &iINCStream::dataReceived, &client,
        [&](xuint32 sequence, bool broadcast, xint64, iByteArray data) {
            EXPECT_EQ(receiverThread, iThread::currentThreadHd());
            EXPECT_EQ(payload, data);
            ++received;
            stream.ackDataReceived(sequence, broadcast, data.size());
        }));
    ASSERT_TRUE(iObject::connect(&server, &iINCServer::streamOpened, &server,
        [&](iINCConnection* connection, xuint32 channel, iString, xuint32) {
            for (int index = 0; index < frameCount; ++index) {
                sent.push_back(server.sendBinaryData(connection, channel, 0, payload));
                iThread::yieldCurrentThread();
            }
        }));
    ASSERT_TRUE(stream.attach(iINCStream::MODE_READ));
    const auto deliveryDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deliveryDeadline) {
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
        bool completed = sent.size() == static_cast<size_t>(frameCount);
        for (size_t index = 0; index < sent.size(); ++index)
            completed = completed && sent[index] && sent[index]->getState() != iINCOperation::STATE_RUNNING;
        if (completed)
            break;
    }
    EXPECT_EQ(iINCStream::STATE_ATTACHED, stream.state());
    EXPECT_EQ(frameCount, received);
    ASSERT_EQ(static_cast<size_t>(frameCount), sent.size());
    for (size_t index = 0; index < sent.size(); ++index) {
        ASSERT_TRUE(sent[index]);
        EXPECT_EQ(iINCOperation::STATE_DONE, sent[index]->getState());
        iINCTagStruct reply = sent[index]->resultData();
        xint32 written = -1;
        EXPECT_TRUE(reply.getInt32(written));
        EXPECT_EQ(payload.size(), written);
    }
    client.close();
}

TEST_F(SharedMemoryNegotiationRegression, StreamWritesAcquiredBuffer)
{
    iINCContext client(iString("AcquireClient"));
    iINCContextConfig config;
    config.setEnableIOThread(false);
    config.setSharedMemoryType(MEMTYPE_SHARED_POSIX);
    config.setMaxReconnectAttempts(0);
    client.setConfig(config);
    ASSERT_EQ(INC_OK, client.connectTo(iString("unix://") + iString::fromUtf8(socketName)));
    const auto connectDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (client.state() != iINCContext::STATE_CONNECTED && std::chrono::steady_clock::now() < connectDeadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    ASSERT_EQ(iINCContext::STATE_CONNECTED, client.state());

    iINCStream stream(iString("AcquireStream"), &client);
    // The pool comes with the first stream's negotiation.
    EXPECT_TRUE(stream.acquireBuffer(64).isNull());
    ASSERT_TRUE(stream.attach(iINCStream::MODE_WRITE));
    const auto attachDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (stream.state() != iINCStream::STATE_ATTACHED && std::chrono::steady_clock::now() < attachDeadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    ASSERT_EQ(iINCStream::STATE_ATTACHED, stream.state());

    iByteArray buffer = stream.acquireBuffer(64);
    ASSERT_FALSE(buffer.isNull());
    // The buffer is the block's only holder, so it is filled in place
    const char* block = buffer.constData();
    ASSERT_EQ(block, buffer.data());
    std::memset(buffer.data(), 'z', 64);
    server.binaryResult = 64;
    iSharedDataPointer<iINCOperation> operation = stream.write(0, buffer);
    ASSERT_TRUE(operation);
    // The server reads the block now, so changing the buffer copies it instead
    EXPECT_NE(block, buffer.data());
    std::memset(buffer.data(), 'w', 64);
    const auto writeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (operation->getState() == iINCOperation::STATE_RUNNING && std::chrono::steady_clock::now() < writeDeadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
    EXPECT_EQ(iINCOperation::STATE_DONE, operation->getState());
    EXPECT_EQ(iByteArray(64, 'z'), server.received);
    client.close();
}

// Counts warnings logged by iINCProtocol::enableMempool while alive; all output still reaches the previous target.
struct MempoolWarningCapture {
    MempoolWarningCapture() : count(0) {
        iLogTarget target = {this, &threshold, &filter, &meta, &data};
        previous = iLogger::setDefaultTarget(target);
    }
    ~MempoolWarningCapture() { iLogger::setDefaultTarget(previous); }
    static MempoolWarningCapture* self(void* user) { return static_cast<MempoolWarningCapture*>(user); }
    static void threshold(void* user, const char* patterns, bool reset) {
        self(user)->previous.setThreshold(self(user)->previous.user_data, patterns, reset);
    }
    static bool filter(void* user, const char* tag, iLogLevel level) {
        return (level <= ILOG_WARN) || self(user)->previous.filter(self(user)->previous.user_data, tag, level);
    }
    static void meta(void* user, const char* tag, iLogLevel level, const char* file, const char* function, int line, const char* msg, int size) {
        MempoolWarningCapture* capture = self(user);
        if ((level <= ILOG_WARN) && (0 == std::strcmp(function, "enableMempool")))
            ++capture->count;
        if (capture->previous.filter(capture->previous.user_data, tag, level))
            capture->previous.metaCallback(capture->previous.user_data, tag, level, file, function, line, msg, size);
    }
    static void data(void* user, const char* tag, iLogLevel level, const char* file, const char* function, int line, const void* buffer, int size) {
        MempoolWarningCapture* capture = self(user);
        if (capture->previous.filter(capture->previous.user_data, tag, level))
            capture->previous.dataCallback(capture->previous.user_data, tag, level, file, function, line, buffer, size);
    }
    iLogTarget previous;
    int count;
};

TEST_F(SharedMemoryNegotiationRegression, LaterStreamOpenKeepsConnectionPool)
{
    iINCHandshake handshake(iINCHandshake::ROLE_CLIENT);
    iINCHandshakeData data = handshake.localData();
    data.protocolVersion = 1;
    data.nodeName = "ShmClient";
    handshake.setLocalData(data);
    iINCMessage hello(INC_MSG_HANDSHAKE, 0, 1);
    hello.payload().setData(handshake.start());
    sendFrame(hello);
    ASSERT_GE(receiveFrame().size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));

    MempoolWarningCapture warnings;
    for (xuint32 sequence = 2; sequence <= 3; ++sequence) {
        iINCMessage request(INC_MSG_STREAM_OPEN, 0, sequence);
        request.payload().putString(iString::asprintf("ShmChannel%u", sequence));
        request.payload().putUint32(iINCChannel::MODE_READ);
        request.payload().putBool(true);
        request.payload().putUint16(MEMTYPE_SHARED_POSIX);
        request.payload().putBytes(iByteArray("ix-shm-reuse"));
        sendFrame(request);
        const iByteArray wire = receiveFrame();
        ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
        iINCTagStruct result;
        result.setData(wire.mid(sizeof(iINCMessageHeader)));
        xuint32 channel = 0;
        bool negotiation = false;
        xuint16 negotiated = 0;
        ASSERT_TRUE(result.getUint32(channel));
        ASSERT_TRUE(result.getBool(negotiation));
        ASSERT_TRUE(negotiation);
        ASSERT_TRUE(result.getUint16(negotiated));
        EXPECT_EQ(static_cast<int>(MEMTYPE_SHARED_POSIX), static_cast<int>(negotiated));
    }
    EXPECT_EQ(0, warnings.count);
}

// Plays the server end of a unix socket frame by frame for a client that runs on this thread.
class ScriptedServer {
public:
    ScriptedServer()
        : m_path(iString::asprintf("/tmp/ix-scripted-server-%d.sock", static_cast<int>(getpid())).toUtf8())
        , m_listener(-1)
        , m_peer(-1)
    {
        ::unlink(m_path.constData());
        sockaddr_un address = {};
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, m_path.constData(), sizeof(address.sun_path) - 1);
        const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (listener >= 0 && 0 == ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address))
            && 0 == ::listen(listener, 1))
            m_listener = listener;
        else if (listener >= 0)
            ::close(listener);
    }

    ~ScriptedServer()
    {
        if (m_peer >= 0) ::close(m_peer);
        if (m_listener >= 0) ::close(m_listener);
        ::unlink(m_path.constData());
    }

    bool isListening() const { return m_listener >= 0; }

    /// Connects @a client with POSIX shared memory offered and completes its handshake.
    bool connectClient(iINCContext& client)
    {
        iINCContextConfig config;
        config.setEnableIOThread(false);
        config.setSharedMemoryType(MEMTYPE_SHARED_POSIX);
        config.setMaxReconnectAttempts(0);
        client.setConfig(config);
        if (INC_OK != client.connectTo(iString("unix://") + iString::fromUtf8(m_path)))
            return false;

        const auto acceptDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (m_peer < 0 && std::chrono::steady_clock::now() < acceptDeadline) {
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
            pollfd pending = {m_listener, POLLIN, 0};
            if (::poll(&pending, 1, 10) > 0) m_peer = ::accept(m_listener, nullptr, nullptr);
        }

        iINCMessage hello(INC_MSG_INVALID, 0, 0);
        if (m_peer < 0 || !readFrame(hello) || INC_MSG_HANDSHAKE != hello.type())
            return false;
        iINCServerConfig serverConfig;
        iINCHandshake handshake(iINCHandshake::ROLE_SERVER);
        handshake.setServerConfig(&serverConfig);
        iINCMessage welcome(INC_MSG_HANDSHAKE_ACK, 1, hello.sequenceNumber());
        welcome.payload().setData(handshake.processHandshake(hello.payload().data()));
        if (!writeFrame(welcome))
            return false;
        const auto connectDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (client.state() != iINCContext::STATE_CONNECTED && std::chrono::steady_clock::now() < connectDeadline)
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
        return iINCContext::STATE_CONNECTED == client.state();
    }

    /// Answers the STREAM_OPEN of @a stream with the given shared memory offer and waits until it attaches.
    bool attachStream(iINCStream& stream, xuint16 type, const iByteArray& name, xint32 size)
    {
        iINCMessage open(INC_MSG_INVALID, 0, 0);
        if (!stream.attach(iINCStream::MODE_READ) || !readFrame(open) || INC_MSG_STREAM_OPEN != open.type())
            return false;
        iINCMessage reply(INC_MSG_STREAM_OPEN_ACK, open.channelID(), open.sequenceNumber());
        reply.payload().putUint32(7);
        reply.payload().putBool(true);
        reply.payload().putUint16(type);
        reply.payload().putBytes(name);
        reply.payload().putInt32(size);
        if (!writeFrame(reply))
            return false;
        const auto attachDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (stream.state() != iINCStream::STATE_ATTACHED && std::chrono::steady_clock::now() < attachDeadline)
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
        return iINCStream::STATE_ATTACHED == stream.state();
    }

private:
    bool readFrame(iINCMessage& message)
    {
        iByteArray wire;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
            char buffer[4096];
            const ssize_t size = ::recv(m_peer, buffer, sizeof(buffer), MSG_DONTWAIT);
            if (size > 0) wire.append(buffer, size);
            if (wire.size() < static_cast<xsizetype>(sizeof(iINCMessageHeader))) continue;
            const xint32 length = message.parseHeader(iByteArrayView(wire.constData(), sizeof(iINCMessageHeader)));
            if (length < 0) return false;
            if (wire.size() < static_cast<xsizetype>(sizeof(iINCMessageHeader)) + length) continue;
            message.payload().setData(wire.mid(sizeof(iINCMessageHeader), length));
            return true;
        }
        return false;
    }

    bool writeFrame(const iINCMessage& message)
    {
        const iINCMessageHeader header = message.header();
        iByteArray wire(reinterpret_cast<const char*>(&header), sizeof(header));
        wire.append(message.payload().data());
        return ::send(m_peer, wire.constData(), wire.size(), 0) == wire.size();
    }

    const iByteArray m_path;
    int m_listener;
    int m_peer;
};

TEST(SharedMemoryRegression, ClientIgnoresUnofferedServerType)
{
    ScriptedServer server;
    ASSERT_TRUE(server.isListening());
    iINCContext client(iString("UnofferedTypeClient"));
    ASSERT_TRUE(server.connectClient(client));

    // Answer the stream with a private pool the client never offered.
    iINCStream stream(iString("UnofferedTypeStream"), &client);
    EXPECT_TRUE(server.attachStream(stream, MEMTYPE_PRIVATE, iByteArray("ix-unoffered"), 64 * 1024));
    client.close();
}

TEST(SharedMemoryRegression, ClientCapsPoolSizeOfferedByServer)
{
    ScriptedServer server;
    ASSERT_TRUE(server.isListening());
    iINCContext client(iString("OversizedPoolClient"));
    ASSERT_TRUE(server.connectClient(client));

    // 2 GiB is beyond the shared memory limit; the client keeps its configured size instead of aborting.
    iINCStream stream(iString("OversizedPoolStream"), &client);
    ASSERT_TRUE(server.attachStream(stream, MEMTYPE_SHARED_POSIX, iByteArray("ix-shm"), 0x7fffffff));
    EXPECT_FALSE(stream.acquireBuffer(1024).isNull());
    client.close();
}

class UnavailableSharedMemoryRegression : public ConnectionRegression {
protected:
    // memfd support is not built in here, so both the global and per-connection pool creation fail
    void configureServer(iINCServerConfig& config) override {
        config.setDisableSharedMemory(false);
        config.setSharedMemoryType(MEMTYPE_SHARED_MEMFD);
    }
};

TEST_F(UnavailableSharedMemoryRegression, NegotiatedTypeMatchesServerPool)
{
    iINCHandshake handshake(iINCHandshake::ROLE_CLIENT);
    iINCHandshakeData data = handshake.localData();
    data.protocolVersion = 1;
    data.nodeName = "ShmClient";
    handshake.setLocalData(data);
    iINCMessage hello(INC_MSG_HANDSHAKE, 0, 1);
    hello.payload().setData(handshake.start());
    sendFrame(hello);
    ASSERT_GE(receiveFrame().size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));

    iINCMessage request(INC_MSG_STREAM_OPEN, 0, 2);
    request.payload().putString(iString("ShmChannel"));
    request.payload().putUint32(iINCChannel::MODE_READ);
    request.payload().putBool(true);
    request.payload().putUint16(MEMTYPE_SHARED_MEMFD | MEMTYPE_SHARED_POSIX);
    request.payload().putBytes(iByteArray("ix-shm-unavailable"));
    sendFrame(request);
    const iByteArray wire = receiveFrame();
    ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    iINCTagStruct result;
    result.setData(wire.mid(sizeof(iINCMessageHeader)));
    xuint32 channel = 0;
    bool negotiation = false;
    xuint16 negotiated = 0xffff;
    ASSERT_TRUE(result.getUint32(channel));
    ASSERT_TRUE(result.getBool(negotiation));
    ASSERT_TRUE(negotiation);
    ASSERT_TRUE(result.getUint16(negotiated));

    iSharedDataPointer<iMemPool> pool;
    for (iObject* child : server.accepted->children()) {
        if (std::strcmp(child->metaObject()->className(), "iINCProtocol") == 0)
            pool = static_cast<iINCProtocol*>(child)->mempool();
    }
    EXPECT_EQ(pool ? static_cast<int>(pool->type()) : 0, static_cast<int>(negotiated));
}

class SharedMemoryFallbackRegression : public ConnectionRegression {
protected:
    void configureServer(iINCServerConfig& config) override {
        config.setDisableSharedMemory(false);
        config.setSharedMemoryType(MEMTYPE_SHARED_MEMFD | MEMTYPE_SHARED_POSIX);
    }
};

// A preferred type the build cannot create (memfd here) must not disable shared memory.
TEST_F(SharedMemoryFallbackRegression, UnavailablePreferredTypeFallsBackToNextType)
{
    iINCHandshake handshake(iINCHandshake::ROLE_CLIENT);
    iINCHandshakeData data = handshake.localData();
    data.protocolVersion = 1;
    data.nodeName = "ShmClient";
    handshake.setLocalData(data);
    iINCMessage hello(INC_MSG_HANDSHAKE, 0, 1);
    hello.payload().setData(handshake.start());
    sendFrame(hello);
    ASSERT_GE(receiveFrame().size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));

    iINCMessage request(INC_MSG_STREAM_OPEN, 0, 2);
    request.payload().putString(iString("ShmChannel"));
    request.payload().putUint32(iINCChannel::MODE_READ);
    request.payload().putBool(true);
    request.payload().putUint16(MEMTYPE_SHARED_MEMFD | MEMTYPE_SHARED_POSIX);
    request.payload().putBytes(iByteArray("ix-shm-fallback"));
    sendFrame(request);
    const iByteArray wire = receiveFrame();
    ASSERT_GE(wire.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    iINCTagStruct result;
    result.setData(wire.mid(sizeof(iINCMessageHeader)));
    xuint32 channel = 0;
    bool negotiation = false;
    xuint16 negotiated = 0;
    ASSERT_TRUE(result.getUint32(channel));
    ASSERT_TRUE(result.getBool(negotiation));
    ASSERT_TRUE(negotiation);
    ASSERT_TRUE(result.getUint16(negotiated));

    iSharedDataPointer<iMemPool> pool;
    for (iObject* child : server.accepted->children()) {
        if (std::strcmp(child->metaObject()->className(), "iINCProtocol") == 0)
            pool = static_cast<iINCProtocol*>(child)->mempool();
    }
    ASSERT_TRUE(pool);
    EXPECT_NE(0, static_cast<int>(negotiated));
    EXPECT_EQ(static_cast<int>(pool->type()), static_cast<int>(negotiated));
}

TEST_F(OperationRegression, ConcurrentCancellationCallsOnce)
{
    for (int round = 0; round < 200; ++round) {
        iINCMessage message(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
        iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(message);
        ASSERT_TRUE(operation);
        std::atomic<int> calls(0);
        std::atomic<bool> start(false);
        operation->setFinishedCallback([](iINCOperation* completed, void* data) {
            ++*static_cast<std::atomic<int>*>(data);
            EXPECT_EQ(iINCOperation::STATE_CANCELLED, completed->getState());
        }, &calls);
        std::thread firstCanceller([&]() {
            while (!start.load()) std::this_thread::yield();
            operation->cancel();
        });
        std::thread secondCanceller([&]() {
            while (!start.load()) std::this_thread::yield();
            operation->cancel();
        });
        start.store(true);
        firstCanceller.join();
        secondCanceller.join();
        EXPECT_EQ(0, calls.load());
        iCoreApplication::dispatchPostedEvents(protocol, iEvent::MetaCall);
        EXPECT_EQ(1, calls.load());
        protocol->releaseOperation(operation.data());
    }
}

TEST_F(OperationRegression, LateCallbackCanClearItself)
{
    iINCMessage message(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(message);
    ASSERT_TRUE(operation);
    operation->cancel();
    iCoreApplication::dispatchPostedEvents(protocol, iEvent::MetaCall);
    int calls = 0;
    operation->setFinishedCallback([](iINCOperation* completed, void* data) {
        ++*static_cast<int*>(data);
        completed->setFinishedCallback(nullptr);
        completed->cancel();
    }, &calls);
    EXPECT_EQ(1, calls);
    protocol->releaseOperation(operation.data());
}

TEST_F(OperationRegression, CancellationFromAnotherThreadRunsOnProtocolThread)
{
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    iINCMessage message(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(message);
    ASSERT_TRUE(operation);
    std::atomic<xintptr> callbackThread(0);
    operation->setFinishedCallback([](iINCOperation*, void* data) {
        static_cast<std::atomic<xintptr>*>(data)->store(iThread::currentThreadHd());
    }, &callbackThread);
    operation->cancel();
    EXPECT_EQ(iINCOperation::STATE_RUNNING, operation->getState());
    EXPECT_EQ(0, callbackThread.load());

    worker.start();
    EXPECT_TRUE(iObject::invokeMethod(protocol, &iObject::thread, BlockingQueuedConnection));
    EXPECT_EQ(iINCOperation::STATE_CANCELLED, operation->getState());
    EXPECT_EQ(worker.threadHd(), callbackThread.load());
    operation->setFinishedCallback(nullptr);
    EXPECT_TRUE(iObject::invokeMethod(protocol, &iINCProtocol::releaseOperation,
                                     operation.data(), BlockingQueuedConnection));
    operation.reset();
    worker.exit();
    EXPECT_TRUE(worker.wait(3000));
    EXPECT_TRUE(device->moveToThread(iThread::currentThread()));
    EXPECT_TRUE(protocol->moveToThread(iThread::currentThread()));
}

TEST_F(OperationRegression, ClearBeforeCompletionSuppressesCallback)
{
    iINCMessage message(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    iSharedDataPointer<iINCOperation> operation = protocol->sendMessage(message);
    int calls = 0;
    operation->setFinishedCallback([](iINCOperation*, void* data) {
        ++*static_cast<int*>(data);
    }, &calls);
    operation->setFinishedCallback(nullptr);
    operation->cancel();
    iCoreApplication::dispatchPostedEvents(protocol, iEvent::MetaCall);
    EXPECT_EQ(iINCOperation::STATE_CANCELLED, operation->getState());
    EXPECT_EQ(0, calls);
    protocol->releaseOperation(operation.data());
}

TEST_F(INCProtocolUnitTest, Constructor) {
    EXPECT_NE(protocol, nullptr);
    EXPECT_EQ(protocol->device(), device);
}

TEST_F(INCProtocolUnitTest, NextSequence) {
    xuint32 seq1 = protocol->nextSequence();
    xuint32 seq2 = protocol->nextSequence();
    EXPECT_EQ(seq2, seq1 + 1);
}

TEST_F(INCProtocolUnitTest, SendMessage) {
    iINCMessage msg(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    
    iINCTagStruct tags;
    tags.putInt32(100);
    msg.payload().setData(tags.data());

    auto op = protocol->sendMessage(msg);
    ASSERT_NE(op, nullptr);
    
    // Verify data was written to device
    EXPECT_GT(device->lastWrittenData.size(), sizeof(iINCMessageHeader));
    
    // Verify magic
    const iINCMessageHeader* hdr = reinterpret_cast<const iINCMessageHeader*>(device->lastWrittenData.constData());
    EXPECT_EQ(hdr->magic, iINCMessageHeader::MAGIC);
}

TEST_F(INCProtocolUnitTest, SendInvalidMessage) {
    iINCMessage msg(INC_MSG_INVALID, 0, 0);
    auto op = protocol->sendMessage(msg);
    ASSERT_NE(op, nullptr);
}

TEST_F(INCProtocolUnitTest, ReceiveMessage) {
    int receivedCount = 0;
    iINCMessage lastMsg(INC_MSG_INVALID, 0, 0);

    iObject::connect(protocol, &iINCProtocol::messageReceived, protocol, [&](const iINCMessage& msg) {
        lastMsg = msg;
        receivedCount++;
    });

    iINCMessage msg(INC_MSG_METHOD_REPLY, 1, 100);
    iINCTagStruct tags;
    tags.putInt32(200);
    msg.payload().setData(tags.data());
    
    iINCMessageHeader hdr = msg.header();
    iByteArray header(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    iByteArray payload = msg.payload().data();
    
    // Simulate receiving header
    device->simulateDataReceived(header);
    
    // Simulate receiving payload
    device->simulateDataReceived(payload);
    
    EXPECT_EQ(receivedCount, 1);
    EXPECT_EQ(lastMsg.type(), INC_MSG_METHOD_REPLY);
    EXPECT_EQ(lastMsg.sequenceNumber(), 100);
}

TEST_F(INCProtocolUnitTest, SendBinaryDataCopyIsNoAckAndCreatesNoOperation) {
    const iINCMetrics::Snapshot before = protocol->metrics().snapshot();
    iByteArray data(100, 'A');
    auto op = protocol->sendBinaryData(1, true, 0, data);

    EXPECT_EQ(op, nullptr);
    EXPECT_GT(device->lastWrittenData.size(), sizeof(iINCMessageHeader));

    const iINCMessageHeader* hdr = reinterpret_cast<const iINCMessageHeader*>(
            device->lastWrittenData.constData());
    EXPECT_EQ(hdr->type, INC_MSG_BINARY_DATA);
    EXPECT_NE(hdr->flags & INC_MSG_FLAG_NOACK, 0);
    EXPECT_EQ(hdr->flags & INC_MSG_FLAG_SHM_DATA, 0);

    const iINCMetrics::Snapshot after = protocol->metrics().snapshot();
    EXPECT_EQ(after.operationsCreated, before.operationsCreated);
}

TEST_F(INCProtocolUnitTest, SendBinaryDataCopyAtLimitIsComplete) {
    constexpr xsizetype binaryEnvelopeSize = 15;
    const xsizetype maxDataSize = iINCMessageHeader::MAX_MESSAGE_SIZE - binaryEnvelopeSize;
    const iByteArray data(maxDataSize, 'L');

    EXPECT_EQ(protocol->sendBinaryData(1, true, 42, data), nullptr);
    ASSERT_EQ(device->lastWrittenData.size(),
              sizeof(iINCMessageHeader) + iINCMessageHeader::MAX_MESSAGE_SIZE);

    const iINCMessageHeader* header = reinterpret_cast<const iINCMessageHeader*>(
            device->lastWrittenData.constData());
    EXPECT_EQ(header->length, iINCMessageHeader::MAX_MESSAGE_SIZE);

    iINCTagStruct payload;
    payload.setData(device->lastWrittenData.mid(sizeof(iINCMessageHeader)));
    xint64 pos = 0;
    iByteArray received;
    ASSERT_TRUE(payload.getInt64(pos));
    ASSERT_TRUE(payload.getBytes(received));
    EXPECT_TRUE(payload.eof());
    EXPECT_EQ(pos, 42);
    EXPECT_EQ(received, data);
}

TEST_F(INCProtocolUnitTest, SendBinaryDataCopyOverLimitIsRejected) {
    constexpr xsizetype binaryEnvelopeSize = 15;
    const xsizetype maxDataSize = iINCMessageHeader::MAX_MESSAGE_SIZE - binaryEnvelopeSize;
    const iByteArray data(maxDataSize + 1, 'X');
    bool connectionError = false;

    iObject::connect(protocol, &iINCProtocol::errorOccurred, protocol,
        [&](xint32) { connectionError = true; });

    EXPECT_EQ(protocol->sendBinaryData(1, true, 0, data), nullptr);
    EXPECT_FALSE(connectionError);
    EXPECT_TRUE(device->lastWrittenData.isEmpty());
}

TEST_F(OperationRegression, CancelBeforeIoDispatchStillSendsShmFrameAndKeepsLease)
{
    iSharedDataPointer<iMemPool> pool(iMemPool::create(
        "unsent-shm", "unsent-shm", MEMTYPE_SHARED_POSIX, 128 * 1024, false));
    ASSERT_TRUE(pool);
    protocol->enableMempool(pool);
    iMemBlock* block = iMemBlock::new4Pool(pool.data(), 64, 1);
    ASSERT_NE(nullptr, block);
    iByteArray::DataPointer storage(static_cast<iTypedArrayData<char>*>(block),
                                   static_cast<char*>(block->data().value()), 64);
    const iByteArray data(storage);
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    iSharedDataPointer<iINCOperation> operation = protocol->sendBinaryData(1, true, 0, data);
    ASSERT_TRUE(operation);
    operation->cancel();
    EXPECT_EQ(iINCOperation::STATE_RUNNING, operation->getState());
    EXPECT_EQ(1, pool->getStat().nExported);
    worker.start();
    EXPECT_TRUE(iObject::invokeMethod(protocol, &iObject::thread, BlockingQueuedConnection));
    worker.exit();
    EXPECT_TRUE(worker.wait(3000));
    EXPECT_TRUE(protocol->moveToThread(iThread::currentThread()));
    EXPECT_TRUE(device->moveToThread(iThread::currentThread()));
    EXPECT_FALSE(device->lastWrittenData.isEmpty());
    EXPECT_EQ(1, pool->getStat().nExported);
    EXPECT_EQ(iINCOperation::STATE_CANCELLED, operation->getState());

    iINCMessage ack(INC_MSG_BINARY_DATA_ACK, 1, operation->sequenceNumber());
    ack.payload().putInt32(64);
    device->messageReceived(ack);
    EXPECT_EQ(0, pool->getStat().nExported);
    EXPECT_EQ(iINCOperation::STATE_CANCELLED, operation->getState());
}

TEST_F(OperationRegression, CancelBeforeIoDispatchStillSendsControlFrame)
{
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    iSharedDataPointer<iINCOperation> operation =
        protocol->sendMessage(iINCMessage(INC_MSG_STREAM_CLOSE, 7, protocol->nextSequence()));
    ASSERT_TRUE(operation);
    operation->cancel();
    worker.start();
    EXPECT_TRUE(iObject::invokeMethod(protocol, &iObject::thread, BlockingQueuedConnection));
    worker.exit();
    EXPECT_TRUE(worker.wait(3000));
    EXPECT_TRUE(protocol->moveToThread(iThread::currentThread()));
    EXPECT_TRUE(device->moveToThread(iThread::currentThread()));
    ASSERT_GE(device->lastWrittenData.size(), static_cast<xsizetype>(sizeof(iINCMessageHeader)));
    const iINCMessageHeader* header =
        reinterpret_cast<const iINCMessageHeader*>(device->lastWrittenData.constData());
    EXPECT_EQ(INC_MSG_STREAM_CLOSE, header->type);
    EXPECT_EQ(7u, header->channelID);
}

TEST_F(OperationRegression, ProtocolDestructionDropsUnpublishedShmRequest)
{
    iSharedDataPointer<iMemPool> pool(iMemPool::create(
        "discard-shm", "discard-shm", MEMTYPE_SHARED_POSIX, 128 * 1024, false));
    ASSERT_TRUE(pool);
    protocol->enableMempool(pool);
    iMemBlock* block = iMemBlock::new4Pool(pool.data(), 64, 1);
    ASSERT_NE(nullptr, block);
    iByteArray::DataPointer storage(static_cast<iTypedArrayData<char>*>(block),
                                   static_cast<char*>(block->data().value()), 64);
    const iByteArray data(storage);
    ProtocolEventLoopThread worker;
    ASSERT_TRUE(device->moveToThread(&worker));
    ASSERT_TRUE(protocol->moveToThread(&worker));
    iSharedDataPointer<iINCOperation> operation = protocol->sendBinaryData(1, true, 0, data);
    ASSERT_TRUE(operation);
    operation->cancel();
    EXPECT_EQ(1, pool->getStat().nExported);
    ASSERT_TRUE(protocol->moveToThread(iThread::currentThread()));
    ASSERT_TRUE(device->moveToThread(iThread::currentThread()));
    delete protocol;
    protocol = nullptr;
    device = nullptr;
    EXPECT_EQ(iINCOperation::STATE_FAILED, operation->getState());
    EXPECT_EQ(INC_ERROR_DISCONNECTED, operation->errorCode());
    EXPECT_EQ(0, pool->getStat().nExported);
}

TEST_F(INCProtocolUnitTest, CancelledQueuedShmLeaseWaitsForOutOfOrderAck) {
    iSharedDataPointer<iMemPool> pool(iMemPool::create(
            "inc_protocol_shm_lifetime", "inc_protocol_shm_lifetime",
            MEMTYPE_SHARED_POSIX, 256 * 1024, false));
    ASSERT_NE(pool.data(), nullptr);
    protocol->enableMempool(pool);
    device->setMode(iIODevice::NotOpen);

    iMemBlock* firstBlock = iMemBlock::new4Pool(pool.data(), 64, 1);
    iMemBlock* secondBlock = iMemBlock::new4Pool(pool.data(), 64, 1);
    ASSERT_NE(firstBlock, nullptr);
    ASSERT_NE(secondBlock, nullptr);

    iByteArray::DataPointer firstPtr(
            static_cast<iTypedArrayData<char>*>(firstBlock),
            static_cast<char*>(firstBlock->data().value()), 64);
    iByteArray::DataPointer secondPtr(
            static_cast<iTypedArrayData<char>*>(secondBlock),
            static_cast<char*>(secondBlock->data().value()), 64);
    iByteArray firstData(firstPtr);
    iByteArray secondData(secondPtr);

    iSharedDataPointer<iINCOperation> firstOp =
            protocol->sendBinaryData(1, true, 0, firstData);
    iSharedDataPointer<iINCOperation> secondOp =
            protocol->sendBinaryData(1, true, 64, secondData);
    ASSERT_NE(firstOp.data(), nullptr);
    ASSERT_NE(secondOp.data(), nullptr);
    EXPECT_EQ(pool->getStat().nExported, 2);

    secondOp->cancel();
    iCoreApplication::dispatchPostedEvents(protocol, iEvent::MetaCall);
    EXPECT_EQ(iINCOperation::STATE_CANCELLED, secondOp->getState());
    EXPECT_EQ(pool->getStat().nExported, 2);
    protocol->releaseOperation(secondOp.data());
    EXPECT_EQ(pool->getStat().nExported, 2);
    EXPECT_TRUE(device->lastWrittenData.isEmpty());
    device->setMode(iIODevice::ReadWrite);
    protocol->flush();
    EXPECT_FALSE(device->lastWrittenData.isEmpty());

    const auto deliverAck = [this](xuint32 sequence) {
        iINCMessage ack(INC_MSG_BINARY_DATA_ACK, 1, sequence);
        ack.payload().putInt32(64);
        const iINCMessageHeader header = ack.header();
        device->simulateDataReceived(iByteArray(
                reinterpret_cast<const char*>(&header), sizeof(header)));
        device->simulateDataReceived(ack.payload().data());
    };

    deliverAck(secondOp->sequenceNumber());
    EXPECT_EQ(iINCOperation::STATE_CANCELLED, secondOp->getState());
    EXPECT_EQ(pool->getStat().nExported, 1);
    secondOp.reset();
    EXPECT_EQ(pool->getStat().nExported, 1);
    deliverAck(firstOp->sequenceNumber());
    EXPECT_EQ(pool->getStat().nExported, 0);
    firstOp.reset();
    EXPECT_EQ(pool->getStat().nExported, 0);
}

TEST_F(INCProtocolUnitTest, TimedOutShmLeaseWaitsForAck) {
    iSharedDataPointer<iMemPool> pool(iMemPool::create(
            "inc_protocol_shm_timeout", "inc_protocol_shm_timeout",
            MEMTYPE_SHARED_POSIX, 128 * 1024, false));
    ASSERT_NE(pool.data(), nullptr);
    protocol->enableMempool(pool);

    iMemBlock* block = iMemBlock::new4Pool(pool.data(), 64, 1);
    ASSERT_NE(block, nullptr);
    iByteArray::DataPointer ptr(
            static_cast<iTypedArrayData<char>*>(block),
            static_cast<char*>(block->data().value()), 64);
    const iByteArray data(ptr);

    iSharedDataPointer<iINCOperation> op =
            protocol->sendBinaryData(1, true, 0, data);
    ASSERT_NE(op.data(), nullptr);
    EXPECT_EQ(pool->getStat().nExported, 1);

    op->setTimeout(1);
    for (int i = 0; i < 1000 && op->getState() == iINCOperation::STATE_RUNNING; ++i) {
        if (iEventDispatcher::instance()) {
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
        }
        iThread::msleep(1);
    }

    EXPECT_EQ(op->getState(), iINCOperation::STATE_TIMEOUT);
    EXPECT_EQ(pool->getStat().nExported, 1);
    protocol->releaseOperation(op.data());
    EXPECT_EQ(pool->getStat().nExported, 1);
    iINCMessage ack(INC_MSG_BINARY_DATA_ACK, 1, op->sequenceNumber());
    ack.payload().putInt32(64);
    const iINCMessageHeader header = ack.header();
    iByteArray wire(reinterpret_cast<const char*>(&header), sizeof(header));
    wire.append(ack.payload().data());
    device->simulateDataReceived(wire);
    EXPECT_EQ(pool->getStat().nExported, 0);
    EXPECT_EQ(op->getState(), iINCOperation::STATE_TIMEOUT);
}

TEST_F(INCProtocolUnitTest, ShmLeaseIsReleasedWhenSendQueueRejectsFrame) {
    iSharedDataPointer<iMemPool> pool(iMemPool::create(
            "inc_protocol_shm_reject", "inc_protocol_shm_reject",
            MEMTYPE_SHARED_POSIX, 128 * 1024, false));
    ASSERT_NE(pool.data(), nullptr);
    protocol->enableMempool(pool);
    device->setMode(iIODevice::NotOpen);

    for (int i = 0; i < 100; ++i) {
        iINCMessage queued(INC_MSG_BINARY_DATA, 1, protocol->nextSequence());
        queued.setFlags(INC_MSG_FLAG_NOACK);
        queued.payload().putInt64(i);
        queued.payload().putBytes(iByteArray(16, 'Q'));
        EXPECT_EQ(protocol->sendMessage(queued), nullptr);
    }

    iMemBlock* block = iMemBlock::new4Pool(pool.data(), 64, 1);
    ASSERT_NE(block, nullptr);
    iByteArray::DataPointer ptr(
            static_cast<iTypedArrayData<char>*>(block),
            static_cast<char*>(block->data().value()), 64);
    const iByteArray data(ptr);

    iSharedDataPointer<iINCOperation> op =
            protocol->sendBinaryData(1, true, 0, data);
    ASSERT_NE(op.data(), nullptr);
    EXPECT_EQ(op->getState(), iINCOperation::STATE_FAILED);
    EXPECT_EQ(op->errorCode(), INC_ERROR_QUEUE_FULL);
    EXPECT_EQ(pool->getStat().nExported, 0);
    op.reset();
}

TEST_F(INCProtocolUnitTest, ShmLeaseIsReleasedWhenQueuedSendRejectsFrame) {
    iSharedDataPointer<iMemPool> pool(iMemPool::create(
            "inc_protocol_shm_async_reject", "inc_protocol_shm_async_reject",
            MEMTYPE_SHARED_POSIX, 128 * 1024, false));
    ASSERT_NE(pool.data(), nullptr);
    protocol->enableMempool(pool);
    device->setMode(iIODevice::NotOpen);

    for (int i = 0; i < 100; ++i) {
        iINCMessage queued(INC_MSG_BINARY_DATA, 1, protocol->nextSequence());
        queued.setFlags(INC_MSG_FLAG_NOACK);
        queued.payload().putInt64(i);
        queued.payload().putBytes(iByteArray(16, 'Q'));
        EXPECT_EQ(protocol->sendMessage(queued), nullptr);
    }

    iMemBlock* block = iMemBlock::new4Pool(pool.data(), 64, 1);
    ASSERT_NE(block, nullptr);
    iByteArray::DataPointer ptr(
            static_cast<iTypedArrayData<char>*>(block),
            static_cast<char*>(block->data().value()), 64);
    const iByteArray data(ptr);

    ProtocolEventLoopThread worker;
    worker.start();
    const bool movedToWorker = protocol->moveToThread(&worker);
    EXPECT_TRUE(movedToWorker);

    if (movedToWorker) {
        iSharedDataPointer<iINCOperation> op =
                protocol->sendBinaryData(1, true, 0, data);
        EXPECT_NE(op.data(), nullptr);
        if (op) {
            for (int i = 0; i < 1000 && op->getState() == iINCOperation::STATE_RUNNING; ++i) {
                iThread::msleep(1);
            }

            EXPECT_EQ(op->getState(), iINCOperation::STATE_FAILED);
            EXPECT_EQ(op->errorCode(), INC_ERROR_QUEUE_FULL);
            EXPECT_EQ(pool->getStat().nExported, 0);
            op.reset();
        }
    }

    worker.exit();
    worker.wait();
    if (movedToWorker) {
        EXPECT_TRUE(protocol->moveToThread(iThread::currentThread()));
    }
}

TEST_F(INCProtocolUnitTest, ShmLeaseIsReleasedWhenProtocolIsDestroyed) {
    iSharedDataPointer<iMemPool> pool(iMemPool::create(
            "inc_protocol_shm_owner", "inc_protocol_shm_owner",
            MEMTYPE_SHARED_POSIX, 128 * 1024, false));
    ASSERT_NE(pool.data(), nullptr);
    protocol->enableMempool(pool);

    iMemBlock* block = iMemBlock::new4Pool(pool.data(), 64, 1);
    ASSERT_NE(block, nullptr);
    iByteArray::DataPointer ptr(
            static_cast<iTypedArrayData<char>*>(block),
            static_cast<char*>(block->data().value()), 64);
    const iByteArray data(ptr);

    iSharedDataPointer<iINCOperation> op =
            protocol->sendBinaryData(1, true, 0, data);
    ASSERT_NE(op.data(), nullptr);
    EXPECT_EQ(pool->getStat().nExported, 1);

    delete protocol;
    protocol = nullptr;
    device = nullptr;
    EXPECT_EQ(pool->getStat().nExported, 0);

    op.reset();
    EXPECT_EQ(pool->getStat().nExported, 0);
}

TEST_F(INCProtocolUnitTest, ShmLeaseIsReleasedOnAckBeforeProtocolDestruction) {
    iSharedDataPointer<iMemPool> pool(iMemPool::create(
            "inc_protocol_shm_acked_owner", "inc_protocol_shm_acked_owner",
            MEMTYPE_SHARED_POSIX, 128 * 1024, false));
    ASSERT_NE(pool.data(), nullptr);
    protocol->enableMempool(pool);

    iMemBlock* block = iMemBlock::new4Pool(pool.data(), 64, 1);
    ASSERT_NE(block, nullptr);
    iByteArray::DataPointer ptr(
            static_cast<iTypedArrayData<char>*>(block),
            static_cast<char*>(block->data().value()), 64);
    const iByteArray data(ptr);

    iSharedDataPointer<iINCOperation> op =
            protocol->sendBinaryData(1, true, 0, data);
    ASSERT_NE(op.data(), nullptr);

    iINCMessage ack(INC_MSG_BINARY_DATA_ACK, 1, op->sequenceNumber());
    ack.payload().putInt32(64);
    const iINCMessageHeader header = ack.header();
    device->simulateDataReceived(iByteArray(
            reinterpret_cast<const char*>(&header), sizeof(header)));
    device->simulateDataReceived(ack.payload().data());
    EXPECT_EQ(op->getState(), iINCOperation::STATE_DONE);
    EXPECT_EQ(pool->getStat().nExported, 0);

    delete protocol;
    protocol = nullptr;
    device = nullptr;
    EXPECT_EQ(pool->getStat().nExported, 0);

    op.reset();
    EXPECT_EQ(pool->getStat().nExported, 0);
}

TEST_F(INCProtocolUnitTest, NoAckQueueFullDoesNotCreateOperation) {
    device->setMode(iIODevice::NotOpen);
    int errors = 0;
    iObject::connect(protocol, &iINCProtocol::errorOccurred, protocol, [&](xint32 error) {
        EXPECT_EQ(INC_ERROR_QUEUE_FULL, error);
        ++errors;
    });
    const iINCMetrics::Snapshot before = protocol->metrics().snapshot();
    const iByteArray data(16, 'N');

    for (int i = 0; i < 101; ++i) {
        EXPECT_EQ(protocol->sendBinaryData(1, true, i, data), nullptr);
    }

    const iINCMetrics::Snapshot after = protocol->metrics().snapshot();
    EXPECT_EQ(after.operationsCreated, before.operationsCreated);
    EXPECT_EQ(after.sendQueueDrops - before.sendQueueDrops, 1u);
    EXPECT_EQ(0, errors);

    iINCMessage reply(INC_MSG_BINARY_DATA_ACK, 1, 9);
    reply.payload().putInt32(16);
    EXPECT_EQ(nullptr, protocol->sendMessage(reply));
    EXPECT_EQ(0, errors);
    EXPECT_EQ(before.operationsCreated, protocol->metrics().snapshot().operationsCreated);
    EXPECT_EQ(2u, protocol->metrics().snapshot().sendQueueDrops - before.sendQueueDrops);
}

TEST_F(INCProtocolUnitTest, OversizedUntrackedFramesAreDroppedSilently) {
    std::vector<xint32> errors;
    iObject::connect(protocol, &iINCProtocol::errorOccurred, protocol,
                     [&](xint32 error) { errors.push_back(error); });
    const iByteArray huge(iINCMessageHeader::MAX_MESSAGE_SIZE + 1, 'L');

    iINCMessage event(INC_MSG_EVENT, 1, protocol->nextSequence());
    event.payload().putBytes(huge);
    EXPECT_EQ(nullptr, protocol->sendMessage(event));
    EXPECT_TRUE(errors.empty());

    iINCMessage reply(INC_MSG_METHOD_REPLY, 1, 7);
    reply.payload().putBytes(huge);
    EXPECT_EQ(nullptr, protocol->sendMessage(reply));
    EXPECT_TRUE(errors.empty());
    EXPECT_TRUE(device->lastWrittenData.isEmpty());
}

TEST_F(INCProtocolUnitTest, QueueAndSendOnConnect) {
    device->setMode(iIODevice::NotOpen);
    
    iINCMessage msg(INC_MSG_METHOD_CALL, 1, protocol->nextSequence());
    protocol->sendMessage(msg);
    
    // Should not be written yet because device is not writable
    EXPECT_EQ(device->lastWrittenData.size(), 0);
    
    device->setMode(iIODevice::ReadWrite);
    IEMIT device->connected();
    
    // Should be written now
    EXPECT_GT(device->lastWrittenData.size(), 0);
}

TEST_F(INCProtocolUnitTest, QueueFull) {
    bool connectionError = false;
    iObject::connect(protocol, &iINCProtocol::errorOccurred, protocol,
                     [&](xint32) { connectionError = true; });
    // INC_MAX_SEND_QUEUE is 100
    iINCMessage msg(INC_MSG_METHOD_CALL, 1, 0);
    
    // Fill the queue
    // We need to make sure they stay in the queue, so device must NOT be writable
    device->setMode(iIODevice::NotOpen);
    
    for (int i = 0; i < 100; ++i) {
        msg.setSequenceNumber(protocol->nextSequence());
        auto op = protocol->sendMessage(msg);
        ASSERT_NE(op, nullptr);
    }
    
    // Try to send one more
    msg.setSequenceNumber(protocol->nextSequence());
    auto op = protocol->sendMessage(msg);
    
    ASSERT_NE(op, nullptr);
    EXPECT_EQ(op->getState(), iINCOperation::STATE_FAILED);
    EXPECT_EQ(op->errorCode(), INC_ERROR_QUEUE_FULL);
    EXPECT_FALSE(connectionError);
}

TEST_F(INCProtocolUnitTest, ReceiveInvalidHeader) {
    // Magic is 0x494E4300 ("INC\0")
    // Send bad magic
    iByteArray badHeader(32, 'X'); 
    
    bool errorEmitted = false;
    iObject::connect(device, &iINCDevice::errorOccurred, protocol, [&](int err) {
        errorEmitted = true;
        EXPECT_EQ(err, INC_ERROR_PROTOCOL_ERROR);
    });
    
    device->simulateDataReceived(badHeader);
    EXPECT_TRUE(errorEmitted);
}

TEST_F(INCProtocolUnitTest, ReceiveMessageTooLarge) {
    iINCMessage msg(INC_MSG_METHOD_CALL, 1, 1);
    // Header with large payload size
    iINCMessageHeader hdr;
    hdr.magic = iINCMessageHeader::MAGIC;
    hdr.length = 1024 * 1024; // 1MB, limit is 1KB
    
    iByteArray data;
    data.append(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    
    bool errorEmitted = false;
    iObject::connect(device, &iINCDevice::errorOccurred, protocol, [&](int err) {
        errorEmitted = true;
        EXPECT_EQ(err, INC_ERROR_MESSAGE_TOO_LARGE);
    });
    
    device->simulateDataReceived(data);
    EXPECT_TRUE(errorEmitted);
}

TEST_F(INCProtocolUnitTest, Flush) {
    protocol->flush();
    // Should trigger onReadyWrite, which is safe to call
}

TEST_F(INCProtocolUnitTest, ReceiveBinaryDataNoAckSuppressesReply) {
    iINCMessage msg(INC_MSG_BINARY_DATA, 1, 100);
    msg.setFlags(INC_MSG_FLAG_NOACK);
    
    // Payload: [int64 pos][bytes data]
    msg.payload().putInt64(0);
    msg.payload().putBytes(iByteArray(10, 'B'));
    
    iINCMessageHeader hdr = msg.header();
    iByteArray header(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    iByteArray payload = msg.payload().data();
    
    bool binaryReceived = false;
    iObject::connect(protocol, &iINCProtocol::binaryDataReceived, protocol, 
        [&](xuint32 channel, xuint32 seq, bool broadcast,
            xint64 pos, const iByteArray& data) {
        binaryReceived = true;
        EXPECT_EQ(channel, 1);
        EXPECT_EQ(seq, 100);
        EXPECT_TRUE(broadcast);
        EXPECT_EQ(pos, 0);
        EXPECT_EQ(data.size(), 10);
    });
    
    device->simulateDataReceived(header);
    device->simulateDataReceived(payload);
    
    EXPECT_TRUE(binaryReceived);

    EXPECT_EQ(device->lastWrittenData.size(), 0);
}

TEST_F(INCProtocolUnitTest, ReceiveLegacyBinaryDataAcknowledgesOnce) {
    iINCMessage msg(INC_MSG_BINARY_DATA, 1, 101);
    msg.setFlags(INC_MSG_FLAG_NONE);
    msg.payload().putInt64(0);
    msg.payload().putBytes(iByteArray(10, 'C'));

    bool received = false;
    iObject::connect(protocol, &iINCProtocol::binaryDataReceived, protocol,
        [&](xuint32 channel, xuint32 seq, bool broadcast,
            xint64, const iByteArray& data) {
        received = true;
        EXPECT_FALSE(broadcast);
        iINCMessage ack(INC_MSG_BINARY_DATA_ACK, channel, seq);
        ack.payload().putInt32(static_cast<xint32>(data.size()));
        protocol->sendMessage(ack);
    });

    iINCMessageHeader hdr = msg.header();
    device->simulateDataReceived(iByteArray(
            reinterpret_cast<const char*>(&hdr), sizeof(hdr)));
    device->simulateDataReceived(msg.payload().data());

    EXPECT_TRUE(received);
    ASSERT_GT(device->lastWrittenData.size(), sizeof(iINCMessageHeader));
    const iINCMessageHeader* ack = reinterpret_cast<const iINCMessageHeader*>(
            device->lastWrittenData.constData());
    EXPECT_EQ(ack->type, INC_MSG_BINARY_DATA_ACK);
    EXPECT_EQ(ack->seqNum, 101u);
}

TEST_F(INCProtocolUnitTest, ReceiveShmDataAlwaysAcknowledges) {
    iINCMessage msg(INC_MSG_BINARY_DATA, 1, 102);
    msg.setFlags(INC_MSG_FLAG_SHM_DATA | INC_MSG_FLAG_NOACK);

    iINCMessageHeader hdr = msg.header();
    device->simulateDataReceived(iByteArray(
            reinterpret_cast<const char*>(&hdr), sizeof(hdr)));

    ASSERT_GT(device->lastWrittenData.size(), sizeof(iINCMessageHeader));
    const iINCMessageHeader* ack = reinterpret_cast<const iINCMessageHeader*>(
            device->lastWrittenData.constData());
    EXPECT_EQ(ack->type, INC_MSG_BINARY_DATA_ACK);
    EXPECT_EQ(ack->seqNum, 102u);
}

TEST_F(INCProtocolUnitTest, PartialWrite_Header) {
    device->maxWriteSize = 10;
    
    iINCMessage msg(INC_MSG_METHOD_CALL, 1, 1);
    protocol->sendMessage(msg);
    
    // First write: 10 bytes
    EXPECT_EQ(device->lastWrittenData.size(), 10);
    
    // Simulate readyWrite
    device->simulateReadyWrite();
    // Second write: +10 bytes = 20
    EXPECT_EQ(device->lastWrittenData.size(), 20);
    
    // Simulate readyWrite
    device->simulateReadyWrite();
    // Third write: +10 bytes = 30
    EXPECT_EQ(device->lastWrittenData.size(), 30);

    // Simulate readyWrite
    device->simulateReadyWrite();
    // Fourth write: +2 bytes = 32 (Header size)
    EXPECT_EQ(device->lastWrittenData.size(), 32);
}

TEST_F(INCProtocolUnitTest, WriteStallCountsFromTheLastProgress) {
    iINCMessage first(INC_MSG_EVENT, 1, 1);
    first.setFlags(INC_MSG_FLAG_NOACK);
    first.payload().setData(iByteArray(40, 'a'));
    iINCMessage second(INC_MSG_EVENT, 1, 2);
    second.setFlags(INC_MSG_FLAG_NOACK);
    second.payload().setData(iByteArray(40, 'b'));

    // The peer takes only part of the first message
    device->writeBudget = sizeof(iINCMessageHeader) + 20;
    protocol->sendMessage(first);
    protocol->sendMessage(second);
    const xint64 firstStall = protocol->writeBlockedSince();
    ASSERT_GT(firstStall, 0);

    // Later it reads the rest of the first message but nothing of the second
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    device->writeBudget = 20;
    device->simulateReadyWrite();
    EXPECT_EQ(static_cast<xsizetype>(sizeof(iINCMessageHeader) + 40), device->lastWrittenData.size());
    EXPECT_GE(protocol->writeBlockedSince() - firstStall, 40LL * 1000 * 1000);
}

TEST_F(INCProtocolUnitTest, PartialWrite_Payload) {
    device->maxWriteSize = 32; // Header size
    
    iINCMessage msg(INC_MSG_METHOD_CALL, 1, 1);
    iByteArray payload(40, 'A');
    msg.payload().setData(payload);
    
    protocol->sendMessage(msg);
    
    // First write: 32 (header) - Limit hit
    EXPECT_EQ(device->lastWrittenData.size(), 32);
    
    // Simulate readyWrite
    device->simulateReadyWrite();
    // Second write: +32 bytes = 64
    EXPECT_EQ(device->lastWrittenData.size(), 64);

    // Simulate readyWrite
    device->simulateReadyWrite();
    // Third write: +8 bytes = 72
    EXPECT_EQ(device->lastWrittenData.size(), 72);
}

TEST_F(INCProtocolUnitTest, PartialRead_Header) {
    int msgCount = 0;
    iObject::connect(protocol, &iINCProtocol::messageReceived, protocol, [&](const iINCMessage& msg) {
        msgCount++;
    });

    iINCMessage msg(INC_MSG_METHOD_CALL, 1, 1);
    iINCMessageHeader hdr = msg.header();
    iByteArray data(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    
    // Feed first 10 bytes
    device->simulateDataReceived(data.left(10));
    EXPECT_EQ(msgCount, 0);
    
    // Feed rest
    device->simulateDataReceived(data.mid(10));
    EXPECT_EQ(msgCount, 1);
}

TEST_F(INCProtocolUnitTest, PartialRead_Payload) {
    int msgCount = 0;
    iObject::connect(protocol, &iINCProtocol::messageReceived, protocol, [&](const iINCMessage& msg) {
        msgCount++;
        EXPECT_EQ(msg.payload().data().size(), 20);
    });

    iINCMessage msg(INC_MSG_METHOD_CALL, 1, 1);
    iByteArray payload(20, 'B');
    msg.payload().setData(payload);
    
    iINCMessageHeader hdr = msg.header();
    iByteArray header(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    iByteArray fullData = header + payload;
    
    // Feed header + half payload
    device->simulateDataReceived(fullData.left(header.size() + 10));
    EXPECT_EQ(msgCount, 0);
    
    // Feed rest
    device->simulateDataReceived(fullData.mid(header.size() + 10));
    EXPECT_EQ(msgCount, 1);
}

TEST_F(INCProtocolUnitTest, WriteError) {
    device->simulateWriteError = true;
    
    bool errorOccurred = false;
    iObject::connect(protocol, &iINCProtocol::errorOccurred, protocol, [&](int err) {
        errorOccurred = true;
        EXPECT_EQ(err, INC_ERROR_WRITE_FAILED);
    });
    
    iINCMessage msg(INC_MSG_METHOD_CALL, 1, 1);
    protocol->sendMessage(msg);
    
    // First write succeeds (header), but partial. Wait for readyWrite event.
    device->simulateReadyWrite();

    EXPECT_TRUE(errorOccurred);
}

TEST_F(INCProtocolUnitTest, PartialWrite_Error) {
    device->maxWriteSize = 10;
    
    iINCMessage msg(INC_MSG_METHOD_CALL, 1, 1);
    protocol->sendMessage(msg);
    
    // First write: 10 bytes
    EXPECT_EQ(device->lastWrittenData.size(), 10);
    
    // Simulate readyWrite -> Second write: 10 bytes
    device->simulateReadyWrite();
    EXPECT_EQ(device->lastWrittenData.size(), 20);
    
    // Now inject error
    device->simulateWriteError = true;
    
    bool errorOccurred = false;
    iObject::connect(protocol, &iINCProtocol::errorOccurred, protocol, [&](int err) {
        errorOccurred = true;
        EXPECT_EQ(err, INC_ERROR_WRITE_FAILED);
    });
    
    // Simulate readyWrite -> Third write (remaining 12 bytes) -> Fail
    device->simulateReadyWrite();
    
    EXPECT_TRUE(errorOccurred);
}

TEST_F(INCProtocolUnitTest, PayloadWrite_Error) {
    device->maxWriteSize = 32; // Header size
    
    iINCMessage msg(INC_MSG_METHOD_CALL, 1, 1);
    iByteArray payload(10, 'A');
    msg.payload().setData(payload);
    
    bool errorOccurred = false;
    iObject::connect(protocol, &iINCProtocol::errorOccurred, protocol, [&](int err) {
        errorOccurred = true;
        EXPECT_EQ(err, INC_ERROR_WRITE_FAILED);
    });
    
    protocol->sendMessage(msg);
    
    // First write: 32 bytes (header) should have succeeded.
    EXPECT_EQ(device->lastWrittenData.size(), 32);

    // Set error for next write
    device->simulateWriteError = true;
    
    // Trigger next write (payload)
    device->simulateReadyWrite();

    EXPECT_TRUE(errorOccurred);
    // lastWrittenData size should remain 32 because second write failed
    EXPECT_EQ(device->lastWrittenData.size(), 32); 
}

TEST_F(INCProtocolUnitTest, ReceiveSHM_NoImport) {
    iINCMessage msg(INC_MSG_BINARY_DATA, 1, 100);
    msg.setFlags(INC_MSG_FLAG_SHM_DATA);
    
    iINCMessageHeader hdr = msg.header();
    iByteArray header(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    device->simulateDataReceived(header);
    
    // Protocol should send ACK with -1 because m_memImport is null
    // Check that something was written
    EXPECT_GT(device->lastWrittenData.size(), 0);
}
