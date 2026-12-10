#include <gtest/gtest.h>
#include "inc/iudpclientdevice.h"
#include "inc/iudpdevice.h"
#include <core/inc/iincmessage.h>
#include <core/inc/iincerror.h>
#include <core/kernel/ieventdispatcher.h>
#include <core/kernel/ipoll.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <chrono>
#include <memory>
#include <vector>

using namespace iShell;

class iUDPClientDeviceTest : public testing::Test {
protected:
    void SetUp() override {
        m_serverDevice = new iUDPDevice(iINCDevice::ROLE_SERVER);
    }

    void TearDown() override {
        delete m_serverDevice;
    }

    iUDPDevice* m_serverDevice;
};

TEST_F(iUDPClientDeviceTest, Constructor) {
    iUDPClientDevice clientDevice(m_serverDevice);
    EXPECT_EQ(clientDevice.role(), iINCDevice::ROLE_CLIENT);
    // isLocal depends on server device, which defaults to false or true depending on implementation
    // Let's just check it doesn't crash
    clientDevice.isLocal();
}

TEST_F(iUDPClientDeviceTest, ConstructorWithAddress) {
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
    struct sockaddr_in* addr = reinterpret_cast<struct sockaddr_in*>(&ss);
    addr->sin_family = AF_INET;
    addr->sin_port = htons(12345);
    inet_pton(AF_INET, "127.0.0.1", &addr->sin_addr);

    iUDPClientDevice clientDevice(m_serverDevice, ss);
    EXPECT_EQ(clientDevice.role(), iINCDevice::ROLE_CLIENT);
    EXPECT_EQ(clientDevice.peerAddress(), "127.0.0.1:12345");
}

TEST_F(iUDPClientDeviceTest, UpdateClientInfo) {
    iUDPClientDevice clientDevice(m_serverDevice);
    
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
    struct sockaddr_in* addr = reinterpret_cast<struct sockaddr_in*>(&ss);
    addr->sin_family = AF_INET;
    addr->sin_port = htons(54321);
    inet_pton(AF_INET, "192.168.1.1", &addr->sin_addr);

    clientDevice.updateClientInfo(ss);
    EXPECT_EQ(clientDevice.peerAddress(), "192.168.1.1:54321");
}

TEST_F(iUDPClientDeviceTest, BytesAvailable) {
    iUDPClientDevice clientDevice(m_serverDevice);
    // Should delegate to server device
    EXPECT_EQ(clientDevice.bytesAvailable(), m_serverDevice->bytesAvailable());
}


class UdpTestReceiver : public iObject {
    IX_OBJECT(UdpTestReceiver)
public:
    void onMessage(iINCMessage msg) {
        m_msg = msg;
        m_received = true;
    }
    iINCMessage m_msg = iINCMessage(INC_MSG_INVALID, 0, 0);
    bool m_received = false;
};

class TestConnectionListener : public iObject {
    IX_OBJECT(TestConnectionListener)
public:
    UdpTestReceiver* m_receiver;
    explicit TestConnectionListener(UdpTestReceiver* r) : m_receiver(r) {}
    
    void onNewConnection(iINCDevice* device) {
        m_device = iobject_cast<iUDPClientDevice*>(device);
        m_connected = true;
        if (m_device && m_receiver) {
             iObject::connect(m_device, &iINCDevice::messageReceived, m_receiver, &UdpTestReceiver::onMessage);
        }
    }
    iUDPClientDevice* m_device = IX_NULLPTR;
    bool m_connected = false;
};

TEST_F(iUDPClientDeviceTest, ReadData) {
    // 1. Bind server
    ASSERT_EQ(m_serverDevice->bindOn("127.0.0.1", 0), INC_OK);
    xuint16 serverPort = m_serverDevice->localPort();
    ASSERT_GT(serverPort, 0);

    // 2. Setup Server Listener
    UdpTestReceiver receiver;
    TestConnectionListener listener(&receiver);
    iObject::connect(m_serverDevice, &iINCDevice::newConnection, &listener, &TestConnectionListener::onNewConnection);

    // 3. Create client socket (OS level)
    int clientSock = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(clientSock, 0);
    
    struct sockaddr_in clientAddr;
    memset(&clientAddr, 0, sizeof(clientAddr));
    clientAddr.sin_family = AF_INET;
    clientAddr.sin_addr.s_addr = inet_addr("127.0.0.1");
    clientAddr.sin_port = 0; // Let OS choose
    
    ASSERT_EQ(bind(clientSock, (struct sockaddr*)&clientAddr, sizeof(clientAddr)), 0);
    
    // 4. Send VALID iINCMessage from client socket to server
    iINCMessage msgToSend(INC_MSG_METHOD_CALL, 1, 100);
    msgToSend.payload().setData("HelloUDP");
    
    iINCMessageHeader hdr = msgToSend.header();
    iByteArray packet((const char*)&hdr, sizeof(hdr));
    packet.append(msgToSend.payload().data());

    struct sockaddr_in serverAddrIn;
    memset(&serverAddrIn, 0, sizeof(serverAddrIn));
    serverAddrIn.sin_family = AF_INET;
    serverAddrIn.sin_addr.s_addr = inet_addr("127.0.0.1");
    serverAddrIn.sin_port = htons(serverPort);
    
    sendto(clientSock, packet.constData(), packet.size(), 0, (struct sockaddr*)&serverAddrIn, sizeof(serverAddrIn));
    
    // 5. Read data loop
    for (int i = 0; i < 50; ++i) {
        if (receiver.m_received) break;
        
        // Trigger server read
        m_serverDevice->processRx(); 
        
        usleep(10000);
    }
    
    ASSERT_TRUE(listener.m_connected);
    ASSERT_NE(listener.m_device, nullptr);
    ASSERT_TRUE(receiver.m_received);
    EXPECT_EQ(receiver.m_msg.payload().data().toStdString(), "HelloUDP");

    if (listener.m_device) {
        listener.m_device->close();
        delete listener.m_device;
        listener.m_device = IX_NULLPTR;
    }
    
    close(clientSock);
}

TEST_F(iUDPClientDeviceTest, ReceivedPayloadKeepsJustItsOwnBytes) {
    ASSERT_EQ(m_serverDevice->bindOn("127.0.0.1", 0), INC_OK);
    iObject observer;
    std::unique_ptr<iINCDevice> peer;
    iINCMessage atServer(INC_MSG_INVALID, 0, 0);
    iObject::connect(m_serverDevice, &iINCDevice::newConnection, &observer, [&](iINCDevice* device) {
        peer.reset(device);
        iObject::connect(device, &iINCDevice::messageReceived, &observer, [&](iINCMessage message) { atServer = message; });
    });
    iUDPDevice client(iINCDevice::ROLE_CLIENT);
    ASSERT_EQ(0, client.connectToHost(iString("127.0.0.1"), m_serverDevice->localPort()));
    iINCMessage atClient(INC_MSG_INVALID, 0, 0);
    iObject::connect(&client, &iINCDevice::messageReceived, &observer, [&](iINCMessage message) { atClient = message; });

    // A listener reads one from its peer, a client one from its listener
    iINCMessage request(INC_MSG_METHOD_CALL, 1, 100);
    request.payload().setData("HelloUDP");
    ASSERT_GT(client.writeMessage(request, 0), 0);
    for (int i = 0; (i < 50) && (INC_MSG_INVALID == atServer.type()); ++i) {
        m_serverDevice->processRx();
        usleep(10000);
    }
    ASSERT_NE(nullptr, peer.get());
    ASSERT_GT(peer->writeMessage(request, 0), 0);
    for (int i = 0; (i < 50) && (INC_MSG_INVALID == atClient.type()); ++i) {
        client.processRx();
        usleep(10000);
    }

    // Each payload has a buffer of its own size, not one as large as any datagram can be
    ASSERT_EQ(INC_MSG_METHOD_CALL, atServer.type());
    ASSERT_EQ(INC_MSG_METHOD_CALL, atClient.type());
    EXPECT_EQ("HelloUDP", atServer.payload().data().toStdString());
    EXPECT_EQ("HelloUDP", atClient.payload().data().toStdString());
    EXPECT_EQ(8, atServer.payload().data().capacity());
    EXPECT_EQ(8, atClient.payload().data().capacity());
}

TEST_F(iUDPClientDeviceTest, EmptyDatagramMakesNoPeer) {
    ASSERT_EQ(m_serverDevice->bindOn("127.0.0.1", 0), INC_OK);
    iObject observer;
    std::unique_ptr<iINCDevice> peer;
    int announced = 0;
    iINCMessage received(INC_MSG_INVALID, 0, 0);
    iObject::connect(m_serverDevice, &iINCDevice::newConnection, &observer, [&](iINCDevice* device) {
        ++announced;
        peer.reset(device);
        iObject::connect(device, &iINCDevice::messageReceived, &observer, [&](iINCMessage message) { received = message; });
    });
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(sock, 0);
    struct sockaddr_in server;
    memset(&server, 0, sizeof(server));
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = inet_addr("127.0.0.1");
    server.sin_port = htons(m_serverDevice->localPort());

    // An empty datagram carries no message, so its source does not become a peer by it
    ASSERT_EQ(0, sendto(sock, "", 0, 0, (struct sockaddr*)&server, sizeof(server)));
    for (int i = 0; i < 5; ++i) {
        m_serverDevice->processRx();
        usleep(10000);
    }
    EXPECT_EQ(0, announced);

    // Its first message does
    iINCMessage msg(INC_MSG_METHOD_CALL, 1, 100);
    msg.payload().setData("HelloUDP");
    iINCMessageHeader hdr = msg.header();
    iByteArray packet((const char*)&hdr, sizeof(hdr));
    packet.append(msg.payload().data());
    ASSERT_EQ(packet.size(), sendto(sock, packet.constData(), packet.size(), 0, (struct sockaddr*)&server, sizeof(server)));
    for (int i = 0; (i < 50) && (INC_MSG_INVALID == received.type()); ++i) {
        m_serverDevice->processRx();
        usleep(10000);
    }
    ::close(sock);
    EXPECT_EQ(1, announced);
    EXPECT_EQ(INC_MSG_METHOD_CALL, received.type());
}

TEST_F(iUDPClientDeviceTest, WriteData) {
    // 1. Bind server
    ASSERT_EQ(m_serverDevice->bindOn("127.0.0.1", 0), INC_OK);
    xuint16 serverPort = m_serverDevice->localPort();

    // 2. Create client socket
    int clientSock = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(clientSock, 0);
    
    struct sockaddr_in clientAddr;
    memset(&clientAddr, 0, sizeof(clientAddr));
    clientAddr.sin_family = AF_INET;
    clientAddr.sin_addr.s_addr = inet_addr("127.0.0.1");
    clientAddr.sin_port = 0;
    ASSERT_EQ(bind(clientSock, (struct sockaddr*)&clientAddr, sizeof(clientAddr)), 0);
    socklen_t len = sizeof(clientAddr);
    getsockname(clientSock, (struct sockaddr*)&clientAddr, &len);

    // 3. Create iUDPClientDevice
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
    memcpy(&ss, &clientAddr, sizeof(clientAddr));
    iUDPClientDevice clientDevice(m_serverDevice, ss);

    // 4. Construct INC Message
    iByteArray payload = "Payload";
    iINCMessage msg(INC_MSG_SUBSCRIBE, 0, 123);
    msg.payload().putBytes(payload);
    
    iINCMessageHeader hdr = msg.header();
    iByteArray packet((const char*)&hdr, sizeof(hdr));
    packet.append(msg.payload().data());
    
    // 5. Write data
    // Use writeMessage
    xint64 written = clientDevice.writeMessage(msg, 0);
    EXPECT_GT(written, 0);
    
    // 6. Receive on client socket
    char buf[1024];
    struct sockaddr_in fromAddr;
    socklen_t fromLen = sizeof(fromAddr);
    
    // Set timeout for recvfrom
    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    ssize_t received = recvfrom(clientSock, buf, sizeof(buf), 0, (struct sockaddr*)&fromAddr, &fromLen);
    ASSERT_GT(received, 0);
    
    iByteArray receivedData(buf, received);
    // receivedData should match the serialized message
    EXPECT_EQ(receivedData, packet);
    
    close(clientSock);
}

TEST_F(iUDPClientDeviceTest, Close) {
    iUDPClientDevice clientDevice(m_serverDevice);
    clientDevice.close();
    EXPECT_FALSE(clientDevice.isOpen());
}

TEST_F(iUDPClientDeviceTest, EventMonitoring) {
    iUDPClientDevice clientDevice(m_serverDevice);
    EXPECT_TRUE(clientDevice.startEventMonitoring(nullptr));
    
    clientDevice.configEventAbility(true, true);
    EXPECT_EQ(clientDevice.eventAbility(), IX_IO_IN | IX_IO_OUT);
}

static void sendDatagram(int sock, xuint16 port) {
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = inet_addr("127.0.0.1");
    to.sin_port = htons(port);
    char datagram[64] = {};
    sendto(sock, datagram, sizeof(datagram), 0, (struct sockaddr*)&to, sizeof(to));
}

template <typename Done>
static void pumpUntil(Done done, int milliseconds) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (!done() && std::chrono::steady_clock::now() < deadline)
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
}

TEST_F(iUDPClientDeviceTest, RejectedPeerIsForgotten) {
    ASSERT_EQ(m_serverDevice->bindOn("127.0.0.1", 0), INC_OK);
    ASSERT_TRUE(m_serverDevice->startEventMonitoring(iEventDispatcher::instance()));
    iObject listener;
    std::vector<std::unique_ptr<iINCDevice> > rejected;
    // reject the way iINCServer does when maxConnections is reached
    iObject::connect(m_serverDevice, &iINCDevice::newConnection, &listener, [&](iINCDevice* device) {
        device->close();
        rejected.emplace_back(device);
    });
    int clientSock = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(clientSock, 0);

    for (size_t round = 1; round <= 3; ++round) {
        sendDatagram(clientSock, m_serverDevice->localPort());
        pumpUntil([&]() { return rejected.size() >= round; }, 1000);
    }
    // each datagram is announced once; the refused peer only comes back with the next one
    pumpUntil([]() { return false; }, 50);
    EXPECT_EQ(3u, rejected.size());
    close(clientSock);
}

TEST_F(iUDPClientDeviceTest, ServerClosedWhileAnnouncingLeavesThePeerToItsOwner) {
    ASSERT_EQ(m_serverDevice->bindOn("127.0.0.1", 0), INC_OK);
    ASSERT_TRUE(m_serverDevice->startEventMonitoring(iEventDispatcher::instance()));
    iObject listener;
    std::unique_ptr<iINCDevice> accepted;
    std::vector<xint32> errors;
    iUDPDevice* server = m_serverDevice;
    iObject::connect(m_serverDevice, &iINCDevice::newConnection, &listener, [&](iINCDevice* device) {
        accepted.reset(device);
        iObject::connect(device, &iINCDevice::errorOccurred, &listener, [&](xint32 error) { errors.push_back(error); });
        server->close();  // shut down while the new peer is being announced
    });
    int clientSock = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(clientSock, 0);

    sendDatagram(clientSock, m_serverDevice->localPort());
    pumpUntil([&]() { return accepted.get() != nullptr; }, 1000);
    ASSERT_TRUE(accepted.get() != nullptr);
    EXPECT_FALSE(accepted->isOpen());
    // the owner learns that the socket is gone, as from a failed stream
    EXPECT_EQ(std::vector<xint32>(1, static_cast<xint32>(INC_ERROR_DISCONNECTED)), errors);
    accepted.reset();
    close(clientSock);
}

TEST_F(iUDPClientDeviceTest, WritableSocketResumesWaitingPeer) {
    ASSERT_EQ(m_serverDevice->bindOn("127.0.0.1", 0), INC_OK);
    ASSERT_TRUE(m_serverDevice->startEventMonitoring(iEventDispatcher::instance()));
    iObject listener;
    std::unique_ptr<iINCDevice> peer;
    iObject::connect(m_serverDevice, &iINCDevice::newConnection, &listener, [&](iINCDevice* device) {
        peer.reset(device);
    });
    int clientSock = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(clientSock, 0);
    sendDatagram(clientSock, m_serverDevice->localPort());
    pumpUntil([&]() { return peer.get() != nullptr; }, 1000);
    ASSERT_TRUE(peer.get() != nullptr);

    int resumed = 0;
    iObject::connect(peer.get(), &iIODevice::bytesWritten, &listener, [&](xint64) { ++resumed; });
    // what a protocol does after a short write: wait until the shared socket is writable again
    peer->configEventAbility(true, true);
    pumpUntil([&]() { return resumed > 0; }, 1000);
    EXPECT_GT(resumed, 0);
    peer->configEventAbility(true, false);
    peer.reset();
    close(clientSock);
}

TEST_F(iUDPClientDeviceTest, ServerCloseEndsItsPeers) {
    ASSERT_EQ(m_serverDevice->bindOn("127.0.0.1", 0), INC_OK);
    ASSERT_TRUE(m_serverDevice->startEventMonitoring(iEventDispatcher::instance()));
    iObject listener;
    std::unique_ptr<iINCDevice> peer;
    std::vector<xint32> errors;
    iObject::connect(m_serverDevice, &iINCDevice::newConnection, &listener, [&](iINCDevice* device) {
        peer.reset(device);
        iObject::connect(device, &iINCDevice::errorOccurred, &listener, [&](xint32 error) { errors.push_back(error); });
    });
    int clientSock = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(clientSock, 0);
    sendDatagram(clientSock, m_serverDevice->localPort());
    pumpUntil([&]() { return peer.get() != nullptr; }, 1000);
    ASSERT_TRUE(peer.get() != nullptr);

    // a peer learns that the socket it shares is gone, and is closed
    m_serverDevice->close();
    EXPECT_EQ(std::vector<xint32>(1, static_cast<xint32>(INC_ERROR_DISCONNECTED)), errors);
    EXPECT_FALSE(peer->isOpen());
    peer.reset();
    close(clientSock);
}
