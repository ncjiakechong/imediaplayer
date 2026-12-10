/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    test_inc_admission.cpp
/// @brief   Connection admission, liveness and quota tests of the INC server and client
/////////////////////////////////////////////////////////////////
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>
#include <poll.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <core/inc/iincadmission.h>
#include <core/inc/iincsupervisor.h>
#include <core/inc/iincthreadpool.h>
#include <core/inc/iinccontext.h>
#include <core/inc/iincerror.h>
#include <core/inc/iinchandshake.h>
#include <core/inc/iincmessage.h>
#include <core/inc/iincrouter.h>
#include <core/inc/iincserver.h>
#include <core/inc/iincstream.h>
#include <core/io/ilog.h>
#include <core/kernel/icoreapplication.h>
#include <core/kernel/ievent.h>
#include <core/kernel/ieventdispatcher.h>
#include <core/kernel/ieventloop.h>

using namespace iShell;

namespace {

typedef iINCAdmission Policy;
const xint64 MS = 1000LL * 1000LL;

/// The counts of a policy that keeps all of them itself
struct OwnCounts
{
    explicit OwnCounts(const Policy::Limits& limits) : ledger(limits) {}

    Policy::Ledger ledger;
    Policy::Sources sources;
};

/// A policy on one thread, as a server with a single IO thread has
class StandalonePolicy : private OwnCounts, public Policy
{
public:
    explicit StandalonePolicy(const Policy::Limits& limits)
        : OwnCounts(limits), Policy(limits, ledger, &sources) {}
};

Policy::Limits testLimits()
{
    Policy::Limits limits;
    limits.maxPending = 3;
    limits.maxPendingPerSource = 2;
    limits.maxEstablished = 3;
    limits.maxEstablishedPerSource = 2;
    limits.handshakeTimeout = 100 * MS;
    limits.livenessTimeout = 1000 * MS;
    limits.maxProbesPerSecond = 3;
    return limits;
}

Policy::Source source(iINCPeerKey::Kind kind, xuint64 value, Policy::Transport transport = Policy::STREAM)
{
    Policy::Source origin;
    origin.key = iINCPeerKey(kind, value);
    origin.transport = transport;
    return origin;
}

Policy::Source ipv4(const char* address, Policy::Transport transport = Policy::STREAM)
{
    in_addr parsed;
    ::inet_pton(AF_INET, address, &parsed);
    return source(iINCPeerKey::KIND_IPV4, ntohl(parsed.s_addr), transport);
}

Policy::Source ipv6(const char* address)
{
    in6_addr parsed;
    ::inet_pton(AF_INET6, address, &parsed);
    xuint64 prefix = 0;
    for (int i = 0; i < 8; ++i)
        prefix = (prefix << 8) | parsed.s6_addr[i];
    return source(iINCPeerKey::KIND_IPV6, prefix);
}

Policy::Source user(xuint32 uid) { return source(iINCPeerKey::KIND_USER, uid); }

Policy::Source unknown(Policy::Transport transport = Policy::STREAM)
{
    Policy::Source origin;
    origin.transport = transport;
    return origin;
}

Policy::Source trusted(Policy::Source origin = Policy::Source())
{
    origin.trusted = true;
    return origin;
}

void pump(int milliseconds)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < until) {
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

bool pumpUntil(const std::function<bool()>& done, int milliseconds)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (!done() && std::chrono::steady_clock::now() < until) {
        iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
}

iByteArray frame(const iINCMessage& message)
{
    const iINCMessageHeader header = message.header();
    iByteArray wire(reinterpret_cast<const char*>(&header), sizeof(header));
    wire.append(message.payload().data());
    return wire;
}

iINCMessage clientHandshake(const char* name, xuint32 sequence = 1, xuint32 version = 1, const char* target = nullptr)
{
    iINCHandshake handshake(iINCHandshake::ROLE_CLIENT);
    iINCHandshakeData data = handshake.localData();
    data.protocolVersion = version;
    data.nodeName = iString(name);
    if (target) data.targetServer = iString(target);
    handshake.setLocalData(data);
    iINCMessage hello(INC_MSG_HANDSHAKE, 0, sequence);
    hello.payload().setData(handshake.start());
    return hello;
}

/// What a server answers the handshake of a client with, for a scripted server
iINCMessage serverHandshakeAck(const iINCMessage& hello)
{
    iINCServerConfig config;
    iINCHandshake handshake(iINCHandshake::ROLE_SERVER);
    handshake.setServerConfig(&config);
    iINCMessage ack(INC_MSG_HANDSHAKE_ACK, 1, hello.sequenceNumber());
    ack.payload().setData(handshake.processHandshake(hello.payload().data()));
    return ack;
}

struct Byebye
{
    xint32 error = 0;
};

/// The error code of a BYEBYE, or of the BYEBYE_ACK of sequence 0 that ends a connection at once
bool parseByebye(const iINCMessage& message, Byebye& byebye)
{
    const bool farewell = (INC_MSG_BYEBYE == message.type())
                          || ((INC_MSG_BYEBYE_ACK == message.type()) && (0 == message.sequenceNumber()));
    return farewell && message.payload().getInt32(byebye.error);
}

/// Reads a "key=first/second" counter pair from dumpMetrics()
bool metricPair(const iString& metrics, const char* key, unsigned long long& first, unsigned long long& second)
{
    const std::string text(metrics.toUtf8().constData());
    const size_t at = text.find(key);
    return (std::string::npos != at) && (2 == std::sscanf(text.c_str() + at + std::strlen(key), "%llu/%llu", &first, &second));
}

/// A peer that speaks raw INC frames over a stream socket, pumping the event loop while it waits
/// unless told not to
class RawPeer
{
public:
    explicit RawPeer(int connected) : fd(connected) {}

    explicit RawPeer(const iByteArray& path)
    {
        fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un address = {};
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, path.constData(), sizeof(address.sun_path) - 1);
        if ((fd >= 0) && (0 != ::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)))) {
            ::close(fd);
            fd = -1;
        }
    }

    ~RawPeer() { if (fd >= 0) ::close(fd); }

    bool send(const iINCMessage& message) const
    {
        const iByteArray wire = frame(message);
        return ::send(fd, wire.constData(), wire.size(), 0) == wire.size();
    }

    bool sendHandshake(const char* name) const { return send(clientHandshake(name)); }

    bool handshake(const char* name)
    {
        iINCMessage reply(INC_MSG_INVALID, 0, 0);
        return sendHandshake(name) && receive(reply) && (INC_MSG_HANDSHAKE_ACK == reply.type());
    }

    /// Next frame; false on timeout or once the server closed and nothing is left
    bool receive(iINCMessage& message, int timeoutMs = 2000)
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (true) {
            if (takeFrame(message)) return true;
            if (closed || (std::chrono::steady_clock::now() >= until)) return false;
            if (pumps) iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
            char chunk[4096];
            const ssize_t size = ::recv(fd, chunk, sizeof(chunk), MSG_DONTWAIT);
            if (size > 0) buffer.append(chunk, size);
            else if (0 == size) closed = true;
            else std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    /// First frame of the given type, skipping others such as keepalive pings
    bool receive(iINCMessageType type, iINCMessage& message, int timeoutMs = 2000)
    {
        while (receive(message, timeoutMs))
            if (type == message.type()) return true;
        return false;
    }

    bool waitClosed(int timeoutMs = 2000)
    {
        iINCMessage ignored(INC_MSG_INVALID, 0, 0);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (!closed && (std::chrono::steady_clock::now() < until))
            receive(ignored, 10);
        return closed;
    }

    int fd = -1;
    bool closed = false;
    bool pumps = true;
    iByteArray buffer;

private:
    bool takeFrame(iINCMessage& message)
    {
        const xsizetype headerSize = sizeof(iINCMessageHeader);
        if (buffer.size() < headerSize) return false;
        const xint32 length = message.parseHeader(iByteArrayView(buffer.constData(), headerSize));
        if ((length < 0) || (buffer.size() < headerSize + length)) return false;
        message.payload().setData(buffer.mid(headerSize, length));
        buffer = buffer.mid(headerSize + length);
        return true;
    }
};

/// A peer that speaks raw INC frames over UDP, pumping the event loop while it waits
class DatagramPeer
{
public:
    explicit DatagramPeer(int port)
    {
        fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in address = {};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<uint16_t>(port));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if ((fd >= 0) && (0 != ::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)))) {
            ::close(fd);
            fd = -1;
        }
    }

    ~DatagramPeer() { if (fd >= 0) ::close(fd); }

    bool send(const iINCMessage& message) const
    {
        const iByteArray wire = frame(message);
        return ::send(fd, wire.constData(), wire.size(), 0) == wire.size();
    }

    bool receive(iINCMessage& message, int timeoutMs = 2000) const
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < until) {
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
            char datagram[2048];
            const ssize_t size = ::recv(fd, datagram, sizeof(datagram), MSG_DONTWAIT);
            if (size >= static_cast<ssize_t>(sizeof(iINCMessageHeader))) {
                const xint32 length = message.parseHeader(iByteArrayView(datagram, sizeof(iINCMessageHeader)));
                message.payload().setData(iByteArray(datagram + sizeof(iINCMessageHeader), length));
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    int fd = -1;
};

/// Port of a UDP listener on the loopback interface, or -1
int listenOnUdp(iINCServer& server)
{
    int port = 30000 + (getpid() % 10000);
    for (int attempt = 0; attempt < 20; ++attempt, ++port) {
        if (INC_OK == server.listenOn(iString::asprintf("udp://127.0.0.1:%d", port)))
            return port;
    }
    return -1;
}

/// A unix listener that only accepts when told to, for driving the client against a scripted server
class FakeListener
{
public:
    explicit FakeListener(const iByteArray& socketPath) : path(socketPath)
    {
        ::unlink(path.constData());
        sockaddr_un address = {};
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, path.constData(), sizeof(address.sun_path) - 1);
        fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if ((fd >= 0) && ((0 != ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address))) || (0 != ::listen(fd, 4)))) {
            ::close(fd);
            fd = -1;
        }
    }

    ~FakeListener()
    {
        if (fd >= 0) ::close(fd);
        ::unlink(path.constData());
    }

    int accept(int timeoutMs)
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < until) {
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
            pollfd pending = {fd, POLLIN, 0};
            if (::poll(&pending, 1, 1) > 0) return ::accept(fd, nullptr, nullptr);
        }
        return -1;
    }

    iByteArray path;
    int fd = -1;
};

/// Sends without raising SIGPIPE; -1 once the other side is gone
ssize_t sendQuietly(int fd, const char* data, size_t size)
{
#ifdef MSG_NOSIGNAL
    return ::send(fd, data, size, MSG_NOSIGNAL);
#else
    int on = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
    return ::send(fd, data, size, 0);
#endif
}

/// Counts the warnings and errors one function logs while it is installed; everything is still logged
class WarningCounter
{
public:
    explicit WarningCounter(const char* function) : count(0), m_function(function)
    {
        iLogTarget target = {this, &threshold, &filter, &meta, &data};
        m_previous = iLogger::setDefaultTarget(target);
    }

    ~WarningCounter() { iLogger::setDefaultTarget(m_previous); }

    int count;

private:
    static WarningCounter* self(void* user) { return static_cast<WarningCounter*>(user); }
    static void threshold(void* user, const char* patterns, bool reset)
    {
        self(user)->m_previous.setThreshold(self(user)->m_previous.user_data, patterns, reset);
    }
    static bool filter(void* user, const char* tag, iLogLevel level)
    {
        return (level <= ILOG_WARN) || self(user)->m_previous.filter(self(user)->m_previous.user_data, tag, level);
    }
    static void meta(void* user, const char* tag, iLogLevel level, const char* file, const char* function, int line, const char* msg, int size)
    {
        WarningCounter* counter = self(user);
        if ((level <= ILOG_WARN) && (0 == std::strcmp(function, counter->m_function)))
            ++counter->count;
        if (counter->m_previous.filter(counter->m_previous.user_data, tag, level))
            counter->m_previous.metaCallback(counter->m_previous.user_data, tag, level, file, function, line, msg, size);
    }
    static void data(void* user, const char* tag, iLogLevel level, const char* file, const char* function, int line, const void* buffer, int size)
    {
        WarningCounter* counter = self(user);
        if (counter->m_previous.filter(counter->m_previous.user_data, tag, level))
            counter->m_previous.dataCallback(counter->m_previous.user_data, tag, level, file, function, line, buffer, size);
    }

    iLogTarget m_previous;
    const char* m_function;
};

/// A listener whose failures the test raises by hand
class StubListener : public iINCDevice
{
public:
    StubListener() : iINCDevice(ROLE_SERVER) { setOpenMode(ReadWrite); }

    iString peerAddress(bool) const override { return iString("stub"); }
    bool isLocal() const override { return true; }
    bool startEventMonitoring(iEventDispatcher*) override { monitored = monitorable; return monitorable; }
    void configEventAbility(bool read, bool) override { reading = read; }
    xint64 writeMessage(const iINCMessage&, xint64) override { return -1; }
    void close() override { closed = true; }

    bool monitorable = true;
    bool monitored = false;
    bool reading = true;
    bool closed = false;

protected:
    iByteArray readData(xint64, xint64* readErr) override { if (readErr) *readErr = 0; return iByteArray(); }
    xint64 writeData(const iByteArray&) override { return -1; }
};

class AdmissionServer : public iINCServer
{
public:
    using iINCServer::sendMethodReply;
    using iINCServer::broadcastEvent;

    AdmissionServer() : iINCServer(iString("AdmissionServer"))
    {
        connect(this, &iINCServer::clientConnected, this, &AdmissionServer::onConnected);
        connect(this, &iINCServer::clientReady, this, &AdmissionServer::onReady);
        connect(this, &iINCServer::clientDisconnected, this, &AdmissionServer::onDisconnected);
    }

    void onConnected(iINCConnection*) { ++connected; }
    void onReady(iINCConnection*) { ++ready; }
    void onDisconnected(iINCConnection*) { ++disconnected; }

    int connected = 0;
    int ready = 0;
    int disconnected = 0;
    bool holdCalls = false;
    std::vector<std::pair<iINCConnection*, xuint32> > heldCalls;

protected:
    void handleMethod(iINCConnection* conn, xuint32 seqNum, const iString&, xuint16, const iByteArray& args) override
    {
        if (holdCalls) heldCalls.push_back(std::make_pair(conn, seqNum));
        else sendMethodReply(conn, seqNum, INC_OK, args);
    }

    void handleBinaryData(iINCConnection*, xuint32, xuint32, bool, xint64, const iByteArray&) override {}
};

} // namespace

TEST(INCAdmission, HandshakeDeadlinesExpireOldestFirst)
{
    StandalonePolicy policy(testLimits());
    EXPECT_EQ(-1, policy.nextDeadline());
    ASSERT_EQ(Policy::ADMITTED, policy.accept(1, trusted(), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.accept(2, trusted(), 10 * MS));
    ASSERT_EQ(Policy::ADMITTED, policy.accept(3, trusted(), 20 * MS));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(2, 50 * MS));
    EXPECT_EQ(100 * MS, policy.nextDeadline());

    // Traffic never extends a deadline, and an established connection has none
    xuint32 id = 0;
    EXPECT_FALSE(policy.takeExpired(99 * MS, &id));
    std::vector<xuint32> expired;
    while (policy.takeExpired(500 * MS, &id))
        expired.push_back(id);
    EXPECT_EQ((std::vector<xuint32>{1, 3}), expired);
    EXPECT_EQ(0, policy.pendingCount(Policy::STREAM));
    EXPECT_EQ(1, policy.establishedCount(Policy::STREAM));
    EXPECT_EQ(-1, policy.nextDeadline());
}

TEST(INCAdmission, FullPendingTableRefusesUntilASlotFrees)
{
    StandalonePolicy policy(testLimits());
    for (xuint32 id = 1; id <= 3; ++id)
        ASSERT_EQ(Policy::ADMITTED, policy.accept(id, trusted(), 0));
    EXPECT_TRUE(policy.isPendingFull(Policy::STREAM));
    EXPECT_EQ(Policy::REJECTED_PENDING_FULL, policy.accept(4, trusted(), 0));

    bool established = true;
    policy.remove(2, &established);
    EXPECT_FALSE(established);
    policy.remove(2);
    EXPECT_FALSE(policy.isPendingFull(Policy::STREAM));
    EXPECT_EQ(Policy::ADMITTED, policy.accept(4, trusted(), 0));
    EXPECT_EQ(3, policy.pendingPeak(Policy::STREAM));
}

TEST(INCAdmission, PerSourceLimitsSpareTrustedAndUnknownPeers)
{
    Policy::Limits limits = testLimits();
    limits.maxPending = 10;
    StandalonePolicy policy(limits);
    EXPECT_EQ(Policy::ADMITTED, policy.accept(1, ipv4("192.0.2.1"), 0));
    EXPECT_EQ(Policy::ADMITTED, policy.accept(2, ipv4("192.0.2.1"), 0));
    EXPECT_EQ(Policy::REJECTED_PENDING_PER_SOURCE, policy.accept(3, ipv4("192.0.2.1"), 0));
    EXPECT_EQ(Policy::ADMITTED, policy.accept(4, ipv4("192.0.2.2"), 0));
    EXPECT_EQ(Policy::ADMITTED, policy.accept(5, trusted(ipv4("192.0.2.1")), 0));
    EXPECT_EQ(Policy::ADMITTED, policy.accept(6, unknown(), 0));

    policy.remove(1);
    EXPECT_EQ(Policy::ADMITTED, policy.accept(3, ipv4("192.0.2.1"), 0));
}

TEST(INCAdmission, EstablishRefusesBeyondEitherLimit)
{
    Policy::Limits limits = testLimits();
    limits.maxPending = 10;
    limits.maxPendingPerSource = 10;
    StandalonePolicy policy(limits);
    for (xuint32 id = 1; id <= 5; ++id)
        ASSERT_EQ(Policy::ADMITTED, policy.accept(id, user((id <= 3) ? 1001 : 1002), 0));

    EXPECT_EQ(Policy::ADMITTED, policy.establish(1, 0));
    EXPECT_EQ(Policy::ADMITTED, policy.establish(2, 0));
    EXPECT_EQ(Policy::REJECTED_ESTABLISHED_PER_SOURCE, policy.establish(3, 0));
    EXPECT_FALSE(policy.isEstablished(3));
    EXPECT_EQ(Policy::ADMITTED, policy.establish(4, 0));
    EXPECT_EQ(Policy::REJECTED_ESTABLISHED_FULL, policy.establish(5, 0));

    bool established = false;
    policy.remove(1, &established);
    EXPECT_TRUE(established);
    EXPECT_EQ(Policy::ADMITTED, policy.establish(5, 0));
    EXPECT_EQ(3, policy.establishedCount(Policy::STREAM));
    EXPECT_EQ(1, policy.pendingCount(Policy::STREAM));
}

TEST(INCAdmission, ServingThreadCountsAgainstTheAcceptingThread)
{
    // One IO thread accepts the connections, another one serves them; both count against the same limits
    Policy::Limits limits = testLimits();
    limits.maxEstablishedPerSource = 1;
    Policy::Ledger ledger(limits);
    Policy::Sources acceptorSources;
    Policy acceptor(limits, ledger, &acceptorSources);
    // A thread that only serves connections accepts none, so it keeps no per-source counts
    Policy worker(limits, ledger, nullptr);

    Policy::Ticket first, second, third;
    ASSERT_EQ(Policy::ADMITTED, acceptor.charge(ipv4("192.0.2.1"), 0, first));
    ASSERT_EQ(Policy::ADMITTED, acceptor.charge(ipv4("192.0.2.1"), 0, second));
    worker.track(1, first);
    worker.track(2, second);
    EXPECT_EQ(Policy::REJECTED_PENDING_PER_SOURCE, acceptor.charge(ipv4("192.0.2.1"), 0, third));
    EXPECT_EQ(Policy::ADMITTED, worker.establish(1, 0));
    EXPECT_EQ(Policy::REJECTED_ESTABLISHED_PER_SOURCE, worker.establish(2, 0));
    EXPECT_EQ(1, worker.localEstablished());
    EXPECT_EQ(2, ledger.pendingCount(Policy::STREAM) + ledger.establishedCount(Policy::STREAM));

    // What the worker releases makes room where the source was accepted
    worker.remove(2);
    ASSERT_EQ(Policy::ADMITTED, acceptor.charge(ipv4("192.0.2.1"), 0, third));
    Policy::refund(ledger, third);
    worker.remove(1);
    EXPECT_EQ(0, ledger.pendingCount(Policy::STREAM));
    EXPECT_EQ(0, ledger.establishedCount(Policy::STREAM));
    EXPECT_EQ(Policy::REJECTED_NOT_PENDING, worker.establish(1, 0));
}

TEST(INCAdmission, LedgerReportsWhenThePendingTableFillsOrMakesRoom)
{
    typedef std::vector<std::pair<Policy::Transport, bool> > Changes;
    Policy::Ledger ledger(testLimits());
    Changes changes;
    ledger.setGateHandler([](void* context, Policy::Transport transport, bool full) {
        static_cast<Changes*>(context)->push_back(std::make_pair(transport, full));
    }, &changes);
    Policy::Sources sources;
    Policy policy(testLimits(), ledger, &sources);

    for (xuint32 id = 1; id <= 3; ++id)
        ASSERT_EQ(Policy::ADMITTED, policy.accept(id, trusted(), 0));
    EXPECT_EQ(Changes(1, std::make_pair(Policy::STREAM, true)), changes);
    ASSERT_EQ(Policy::ADMITTED, policy.establish(1, 0));
    ASSERT_EQ(Policy::ADMITTED, policy.accept(4, trusted(), 0));
    policy.remove(4);
    policy.remove(1);
    ASSERT_EQ(4u, changes.size());
    EXPECT_EQ(std::make_pair(Policy::STREAM, false), changes[1]);
    EXPECT_EQ(std::make_pair(Policy::STREAM, true), changes[2]);
    EXPECT_EQ(std::make_pair(Policy::STREAM, false), changes[3]);
}

TEST(INCAdmission, DatagramPeersNeverTakeStreamCapacity)
{
    Policy::Limits limits = testLimits();
    limits.maxPending = 2;
    limits.maxEstablished = 2;
    limits.maxPendingPerSource = 1;
    StandalonePolicy policy(limits);

    // Forged datagram sources fill their own pools, including the per-source count of a real client
    ASSERT_EQ(Policy::ADMITTED, policy.accept(1, ipv4("192.0.2.1", Policy::DATAGRAM), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.accept(2, ipv4("192.0.2.2", Policy::DATAGRAM), 0));
    EXPECT_TRUE(policy.isPendingFull(Policy::DATAGRAM));
    EXPECT_EQ(Policy::REJECTED_PENDING_FULL, policy.accept(3, ipv4("192.0.2.3", Policy::DATAGRAM), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(1, 0));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(2, 0));

    EXPECT_FALSE(policy.isPendingFull(Policy::STREAM));
    EXPECT_EQ(Policy::ADMITTED, policy.accept(4, ipv4("192.0.2.1"), 0));
    EXPECT_EQ(Policy::ADMITTED, policy.establish(4, 0));
    EXPECT_EQ(2, policy.establishedCount(Policy::DATAGRAM));
    EXPECT_EQ(1, policy.establishedCount(Policy::STREAM));
}

TEST(INCAdmission, TrustedRangesSpareTheirClients)
{
    const char* const ranges[] = { "192.0.2.0/24", "2001:db8:1::/48", "uid:1001", "::ffff:198.51.100.9", "2001:db8:9::7/128" };
    Policy::Limits limits = testLimits();
    limits.maxPending = 20;
    limits.maxPendingPerSource = 1;
    for (size_t i = 0; i < sizeof(ranges) / sizeof(ranges[0]); ++i) {
        Policy::TrustedRange range;
        ASSERT_TRUE(Policy::parseTrustedRange(iString(ranges[i]), range)) << ranges[i];
        limits.trusted.push_back(range);
    }
    StandalonePolicy policy(limits);

    // Each of these would otherwise be refused the second time
    const Policy::Source spared[] = {
        ipv4("192.0.2.200"), ipv6("2001:db8:1:ff::1"), user(1001), ipv4("198.51.100.9"),
        ipv6("2001:db8:9::8")  // IPv6 clients are told apart by /64, so a range never gets narrower
    };
    xuint32 id = 0;
    for (size_t i = 0; i < sizeof(spared) / sizeof(spared[0]); ++i) {
        EXPECT_EQ(Policy::ADMITTED, policy.accept(++id, spared[i], 0)) << i;
        EXPECT_EQ(Policy::ADMITTED, policy.accept(++id, spared[i], 0)) << i;
    }

    const Policy::Source charged[] = { ipv4("192.0.3.1"), ipv6("2001:db8:2::1"), user(1002), ipv4("198.51.100.10") };
    for (size_t i = 0; i < sizeof(charged) / sizeof(charged[0]); ++i) {
        EXPECT_EQ(Policy::ADMITTED, policy.accept(++id, charged[i], 0)) << i;
        EXPECT_EQ(Policy::REJECTED_PENDING_PER_SOURCE, policy.accept(++id, charged[i], 0)) << i;
    }

    const char* const malformed[] = { "", "host.example", "192.0.2.0/33", "10.0.0.0/-1", "uid:", "uid:me", "2001:db8::/129" };
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); ++i) {
        Policy::TrustedRange range;
        EXPECT_FALSE(Policy::parseTrustedRange(iString(malformed[i]), range)) << malformed[i];
    }
}

TEST(INCAdmission, KeepaliveProbesBeforeGivingUp)
{
    StandalonePolicy policy(testLimits());
    ASSERT_EQ(Policy::ADMITTED, policy.accept(1, trusted(), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(1, 0));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(1, 5, 0, 100 * MS));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(1, 5, 0, 500 * MS));
    EXPECT_EQ(Policy::PROBE, policy.checkLiveness(1, 5, 0, 600 * MS));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(1, 5, 0, 900 * MS));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(1, 6, 0, 1000 * MS));
    EXPECT_EQ(Policy::PROBE, policy.checkLiveness(1, 6, 0, 1500 * MS));
    EXPECT_EQ(Policy::DEAD, policy.checkLiveness(1, 6, 0, 2000 * MS));

    // A long gap between checks still asks once before giving up
    ASSERT_EQ(Policy::ADMITTED, policy.accept(2, trusted(), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(2, 0));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(2, 1, 0, 0));
    EXPECT_EQ(Policy::PROBE, policy.checkLiveness(2, 1, 0, 5000 * MS));
    EXPECT_EQ(Policy::DEAD, policy.checkLiveness(2, 1, 0, 5100 * MS));
}

TEST(INCAdmission, StalledWritesEndTheConnection)
{
    StandalonePolicy policy(testLimits());
    ASSERT_EQ(Policy::ADMITTED, policy.accept(1, trusted(), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(1, 0));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(1, 1, 100 * MS, 1099 * MS));
    // A peer that keeps sending but stopped reading is cut off as well
    EXPECT_EQ(Policy::STALLED, policy.checkLiveness(1, 2, 100 * MS, 1100 * MS));
}

TEST(INCAdmission, ProbeBudgetRefillsEverySecond)
{
    StandalonePolicy policy(testLimits());
    ASSERT_EQ(Policy::ADMITTED, policy.accept(1, trusted(), 0));
    EXPECT_TRUE(policy.allowProbe(1, 0));
    EXPECT_TRUE(policy.allowProbe(1, 10 * MS));
    EXPECT_TRUE(policy.allowProbe(1, 20 * MS));
    EXPECT_FALSE(policy.allowProbe(1, 30 * MS));
    EXPECT_TRUE(policy.allowProbe(1, 1000 * MS));
}

TEST(INCSupervisor, PausesForResourcesAndRetiresOnlyTheFailedListener)
{
    StubListener first;
    StubListener second;
    AdmissionServer server;
    iINCThreadPool pool(iString("Stub"), iString("Stub"), 1, false, false, 0, &iINCSupervisor::createMember, &iINCSupervisor::memberIdle);
    iINCSupervisor* supervisor = new iINCSupervisor(&server, 1, &pool, 0, new Policy::Ledger(Policy::Limits(), 1));
    supervisor->addListener(&first, 1, 1);
    supervisor->addListener(&second, 1, 1);
    iObject* workers[] = { supervisor };
    ASSERT_TRUE(pool.start(workers, 1));

    // Running out of descriptors pauses accepting for a while; it gives no listener up
    second.errorOccurred(INC_ERROR_RESOURCE_UNAVAILABLE);
    EXPECT_FALSE(second.closed);
    EXPECT_FALSE(first.reading);
    EXPECT_TRUE(pumpUntil([&] { return first.reading && second.reading; }, 1000));

    // A listener that fails for good is closed while the other one keeps serving
    first.errorOccurred(INC_ERROR_CONNECTION_FAILED);
    EXPECT_TRUE(first.closed);
    EXPECT_FALSE(second.closed);
    first.errorOccurred(INC_ERROR_CONNECTION_FAILED);

    second.errorOccurred(INC_ERROR_CONNECTION_FAILED);
    EXPECT_TRUE(second.closed);
}

TEST(INCSupervisor, RetiresAListenerItCannotMonitor)
{
    StubListener broken;
    StubListener working;
    broken.monitorable = false;
    AdmissionServer server;
    iINCThreadPool pool(iString("Stub"), iString("Stub"), 1, false, false, 0, &iINCSupervisor::createMember, &iINCSupervisor::memberIdle);
    iINCSupervisor* supervisor = new iINCSupervisor(&server, 1, &pool, 0, new Policy::Ledger(Policy::Limits(), 1));
    supervisor->addListener(&broken, 1, 1);
    supervisor->addListener(&working, 1, 1);
    iObject* workers[] = { supervisor };
    ASSERT_TRUE(pool.start(workers, 1));

    // It would never accept, so it fails like a listener that breaks later; the other one serves
    supervisor->startListening();
    EXPECT_TRUE(broken.closed);
    EXPECT_TRUE(working.monitored);
    EXPECT_FALSE(working.closed);
}

TEST(INCSupervisor, ListensAndTakesOnNothingOnceThePoolStops)
{
    StubListener listener;
    AdmissionServer server;
    iINCThreadPool pool(iString("Stub"), iString("Stub"), 1, false, false, 0, &iINCSupervisor::createMember, &iINCSupervisor::memberIdle);
    Policy::Ledger* ledger = new Policy::Ledger(Policy::Limits(), 1);
    iINCSupervisor* supervisor = new iINCSupervisor(&server, 1, &pool, 0, ledger);
    supervisor->addListener(&listener, 1, 1);
    iObject* workers[] = { supervisor };
    ASSERT_TRUE(pool.start(workers, 1));

    // Accepted while the pool stops, before close() shuts the supervisor down, it is closed uncounted
    pool.stop();
    StubListener* accepted = new StubListener;
    listener.newConnection(accepted);
    EXPECT_TRUE(accepted->closed);
    EXPECT_EQ(0, ledger->pendingCount(Policy::STREAM));
    iCoreApplication::dispatchPostedEvents(nullptr, iEvent::DeferredDelete);

    // Its start, posted before the pool stopped, may still come; the listener stays unwatched
    supervisor->startListening();
    EXPECT_FALSE(listener.monitored);
}

class AdmissionRegression : public ::testing::Test
{
protected:
    AdmissionServer server;
    iINCServerConfig config;
    iByteArray path;

    void SetUp() override
    {
        static int serial = 0;
        path = iString::asprintf("/tmp/ix-admission-%d-%d.sock", static_cast<int>(getpid()), ++serial).toUtf8();
        ::unlink(path.constData());
        config.setEnableIOThread(false);
        config.setDisableSharedMemory(true);
    }

    void TearDown() override
    {
        server.close();
        iCoreApplication::dispatchPostedEvents(nullptr, iEvent::DeferredDelete);
        ::unlink(path.constData());
    }

    iString url(const iByteArray& socketPath) const { return iString("unix://") + iString::fromUtf8(socketPath); }

    void listen()
    {
        server.setConfig(config);
        ASSERT_EQ(INC_OK, server.listenOn(url(path)));
    }

    static iINCContextConfig clientConfig()
    {
        iINCContextConfig clientConfig;
        clientConfig.setEnableIOThread(false);
        clientConfig.setDisableSharedMemory(true);
        clientConfig.setAutoReconnect(false);
        clientConfig.setMaxReconnectAttempts(0);
        return clientConfig;
    }
};

TEST_F(AdmissionRegression, SilentPeerNeitherHoldsASlotNorOutlivesItsDeadline)
{
    config.setMaxConnections(1);
    config.setHandshakeTimeoutMs(300);
    listen();

    RawPeer silent(path);
    ASSERT_GE(silent.fd, 0);
    ASSERT_TRUE(pumpUntil([&] { return 1 == server.connected; }, 2000));

    // The only connection slot is still free for a client that completes its handshake
    iINCContext client(iString("LegitClient"));
    client.setConfig(clientConfig());
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));
    EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_CONNECTED == client.state(); }, 2000));

    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    ASSERT_TRUE(silent.receive(INC_MSG_BYEBYE_ACK, message));
    ASSERT_TRUE(parseByebye(message, byebye));
    EXPECT_EQ(INC_ERROR_TIMEOUT, byebye.error);
    EXPECT_TRUE(silent.waitClosed());
    EXPECT_EQ(iINCContext::STATE_CONNECTED, client.state());
    client.close();
}

TEST_F(AdmissionRegression, FullPendingTableLeavesNewConnectionsInTheBacklog)
{
    config.setMaxPendingConnections(2);
    listen();

    RawPeer first(path);
    RawPeer second(path);
    ASSERT_TRUE(pumpUntil([&] { return 2 == server.connected; }, 2000));

    // The kernel queues the third connection; nobody mid-handshake is pushed out for it
    RawPeer third(path);
    ASSERT_GE(third.fd, 0);
    pump(200);
    EXPECT_EQ(2, server.connected);

    ASSERT_TRUE(first.handshake("First"));
    EXPECT_TRUE(pumpUntil([&] { return 3 == server.connected; }, 2000));
    EXPECT_TRUE(third.handshake("Third"));
}

TEST_F(AdmissionRegression, HandshakeBeyondConnectionLimitGetsByebye)
{
    config.setMaxConnections(1);
    listen();

    RawPeer admitted(path);
    RawPeer refused(path);
    ASSERT_TRUE(admitted.handshake("Admitted"));
    ASSERT_TRUE(refused.sendHandshake("Refused"));

    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    ASSERT_TRUE(refused.receive(message));
    ASSERT_TRUE(parseByebye(message, byebye));
    EXPECT_EQ(INC_ERROR_TOO_MANY_CONNS, byebye.error);
    EXPECT_TRUE(refused.waitClosed());
    EXPECT_EQ(2, server.connected);
    EXPECT_EQ(1, server.ready);
}

TEST_F(AdmissionRegression, KeepaliveKeepsAnsweringPeersAndDropsSilentOnes)
{
    config.setClientTimeoutMs(400);
    listen();

    iINCContext client(iString("QuietClient"));
    client.setConfig(clientConfig());
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));
    ASSERT_TRUE(pumpUntil([&] { return iINCContext::STATE_CONNECTED == client.state(); }, 2000));

    // The raw peer reads the probes but never answers them
    RawPeer silent(path);
    ASSERT_TRUE(silent.handshake("Silent"));
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    ASSERT_TRUE(silent.receive(INC_MSG_BYEBYE_ACK, message, 3000));
    ASSERT_TRUE(parseByebye(message, byebye));
    EXPECT_EQ(INC_ERROR_TIMEOUT, byebye.error);
    EXPECT_TRUE(silent.waitClosed());

    // The context answered every probe through the same quiet period
    EXPECT_EQ(iINCContext::STATE_CONNECTED, client.state());
    unsigned long long probes = 0;
    unsigned long long timeouts = 0;
    ASSERT_TRUE(metricPair(server.dumpMetrics(), "keepalive probes/timeouts=", probes, timeouts));
    EXPECT_GE(probes, 2u);
    EXPECT_EQ(1u, timeouts);
    client.close();
}

TEST_F(AdmissionRegression, KeepaliveProbesLeaveNothingWaitingForAnAnswer)
{
    config.setClientTimeoutMs(400);
    listen();

    // The peer keeps talking, which keeps it alive, but never answers a probe with a PONG
    RawPeer chatty(path);
    ASSERT_TRUE(chatty.handshake("Chatty"));
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    for (xuint32 i = 0; i < 3; ++i) {
        ASSERT_TRUE(chatty.receive(INC_MSG_PING, message));
        ASSERT_TRUE(chatty.send(iINCMessage(INC_MSG_PING, 0, i + 2)));
    }

    unsigned long long created = 0;
    unsigned long long completed = 0;
    ASSERT_TRUE(metricPair(server.dumpMetrics(), "ops new/done/timeout=", created, completed));
    EXPECT_EQ(0u, created);
    EXPECT_EQ(0, server.disconnected);
}

TEST_F(AdmissionRegression, DescriptorExhaustionPausesAcceptingInsteadOfClosing)
{
    listen();

    struct rlimit original;
    ASSERT_EQ(0, ::getrlimit(RLIMIT_NOFILE, &original));
    const int next = ::dup(0);
    ASSERT_GE(next, 0);
    ::close(next);
    struct rlimit tight = original;
    tight.rlim_cur = static_cast<rlim_t>(next + 8);
    ASSERT_EQ(0, ::setrlimit(RLIMIT_NOFILE, &tight));

    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.constData(), sizeof(address.sun_path) - 1);
    std::vector<int> peers;
    for (int i = 0; i < 32; ++i) {
        const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) break;
        if (0 != ::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address))) {
            ::close(fd);
            break;
        }
        peers.push_back(fd);
    }
    pump(300);
    const bool listening = server.isListening();
    const iString metrics = server.dumpMetrics();
    for (size_t i = 0; i < peers.size(); ++i)
        ::close(peers[i]);
    ASSERT_EQ(0, ::setrlimit(RLIMIT_NOFILE, &original));

    EXPECT_TRUE(listening);
    unsigned long long pendingPauses = 0;
    unsigned long long resourcePauses = 0;
    ASSERT_TRUE(metricPair(metrics, "acceptPauses pending/resource=", pendingPauses, resourcePauses));
    EXPECT_GE(resourcePauses, 1u);

    // Accepting resumes on its own once descriptors are available again
    iINCContext client(iString("LateClient"));
    client.setConfig(clientConfig());
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));
    EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_CONNECTED == client.state(); }, 3000));
    client.close();
}

TEST_F(AdmissionRegression, PingFloodEndsTheConnection)
{
    listen();
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Flooder"));

    iByteArray burst;
    for (xuint32 i = 0; i < 150; ++i)
        burst.append(frame(iINCMessage(INC_MSG_PING, 0, i + 2)));
    ASSERT_EQ(burst.size(), ::send(peer.fd, burst.constData(), burst.size(), 0));

    // The pings within the budget are answered; the rest ends the connection
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    ASSERT_TRUE(peer.receive(INC_MSG_BYEBYE_ACK, message));
    ASSERT_TRUE(parseByebye(message, byebye));
    EXPECT_EQ(INC_ERROR_PROTOCOL_ERROR, byebye.error);
    EXPECT_TRUE(peer.waitClosed());
}

TEST_F(AdmissionRegression, PerConnectionQuotasRefuseTheExcess)
{
    config.setMaxChannelsPerConnection(1);
    config.setMaxSubscriptionsPerConnection(1);
    config.setMaxPendingCallsPerConnection(1);
    server.holdCalls = true;
    listen();

    // A running server keeps the limits it started with
    iINCServerConfig looser = config;
    looser.setMaxChannelsPerConnection(0);
    looser.setMaxSubscriptionsPerConnection(0);
    looser.setMaxPendingCallsPerConnection(0);
    server.setConfig(looser);

    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Greedy"));
    iINCMessage reply(INC_MSG_INVALID, 0, 0);

    auto openStream = [&](xuint32 sequence) {
        iINCMessage open(INC_MSG_STREAM_OPEN, 0, sequence);
        open.payload().putString(iString("stream"));
        open.payload().putUint32(iINCChannel::MODE_READ);
        open.payload().putBool(false);
        return peer.send(open) && peer.receive(reply);
    };
    xuint32 channel = 0;
    ASSERT_TRUE(openStream(2));
    EXPECT_TRUE(reply.payload().getUint32(channel));
    EXPECT_NE(0u, channel);
    xint32 status = INC_OK;
    ASSERT_TRUE(openStream(3));
    EXPECT_TRUE(reply.payload().getInt32(status));
    EXPECT_EQ(INC_ERROR_RESOURCE_UNAVAILABLE, status);

    // A pattern the connection already holds does not count again
    auto subscribe = [&](const char* pattern, xuint32 sequence) {
        iINCMessage request(INC_MSG_SUBSCRIBE, 0, sequence);
        request.payload().putString(iString(pattern));
        xint32 result = INC_ERROR_UNKNOWN;
        return (peer.send(request) && peer.receive(reply) && reply.payload().getInt32(result)) ? result : INC_ERROR_UNKNOWN;
    };
    EXPECT_EQ(INC_OK, subscribe("first.*", 4));
    EXPECT_EQ(INC_ERROR_RESOURCE_UNAVAILABLE, subscribe("second.*", 5));
    EXPECT_EQ(INC_OK, subscribe("first.*", 6));

    // One call may wait for its reply; the next one fails at once until the first is answered
    auto call = [&](xuint32 sequence) {
        iINCMessage request(INC_MSG_METHOD_CALL, 0, sequence);
        request.payload().putUint16(1);
        request.payload().putString(iString("slow"));
        request.payload().putBytes(iByteArray());
        return peer.send(request);
    };
    ASSERT_TRUE(call(7));
    EXPECT_FALSE(peer.receive(reply, 200));
    ASSERT_TRUE(call(8));
    ASSERT_TRUE(peer.receive(reply));
    EXPECT_EQ(8u, reply.sequenceNumber());
    EXPECT_TRUE(reply.payload().getInt32(status));
    EXPECT_EQ(INC_ERROR_RESOURCE_UNAVAILABLE, status);

    ASSERT_EQ(1u, server.heldCalls.size());
    server.sendMethodReply(server.heldCalls[0].first, server.heldCalls[0].second, INC_OK, iByteArray());
    ASSERT_TRUE(peer.receive(reply));
    EXPECT_EQ(7u, reply.sequenceNumber());
    ASSERT_TRUE(call(9));
    EXPECT_FALSE(peer.receive(reply, 200));
    EXPECT_EQ(2u, server.heldCalls.size());
}

TEST_F(AdmissionRegression, RefusedStreamReportsTheError)
{
    config.setMaxChannelsPerConnection(1);
    listen();
    iINCContext client(iString("StreamClient"));
    client.setConfig(clientConfig());
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));
    ASSERT_TRUE(pumpUntil([&] { return iINCContext::STATE_CONNECTED == client.state(); }, 2000));

    iINCStream first(iString("First"), &client);
    iINCStream second(iString("Second"), &client);
    int refusal = INC_OK;
    iObject::connect(&second, &iINCStream::error, &second, [&](int code) { refusal = code; });
    ASSERT_TRUE(first.attach(iINCChannel::MODE_READ));
    ASSERT_TRUE(pumpUntil([&] { return iINCStream::STATE_ATTACHED == first.state(); }, 2000));
    ASSERT_TRUE(second.attach(iINCChannel::MODE_READ));
    EXPECT_TRUE(pumpUntil([&] { return INC_OK != refusal; }, 2000));
    EXPECT_EQ(INC_ERROR_RESOURCE_UNAVAILABLE, refusal);
    EXPECT_EQ(iINCStream::STATE_DETACHED, second.state());
    client.close();
}

TEST_F(AdmissionRegression, StreamDetachedWhileAttachingGivesItsChannelBack)
{
    config.setMaxChannelsPerConnection(1);
    listen();
    int opened = 0;
    int closed = 0;
    iObject::connect(&server, &iINCServer::streamOpened, &server, [&](iINCConnection*, xuint32, iString, xuint32) { ++opened; });
    iObject::connect(&server, &iINCServer::streamClosed, &server, [&](iINCConnection*, xuint32) { ++closed; });

    // The IO thread reads the answers; streams register their channels on the context thread
    iINCContextConfig threaded = clientConfig();
    threaded.setEnableIOThread(true);
    iINCContext client(iString("HastyClient"));
    client.setConfig(threaded);
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));
    ASSERT_TRUE(pumpUntil([&] { return iINCContext::STATE_CONNECTED == client.state(); }, 2000));

    // Detached before the server answered, the stream leaves the channel granted anyway to be released
    {
        iINCStream hasty(iString("Hasty"), &client);
        ASSERT_TRUE(hasty.attach(iINCChannel::MODE_READ));
        hasty.detach();
        EXPECT_EQ(iINCStream::STATE_DETACHED, hasty.state());
    }
    EXPECT_TRUE(pumpUntil([&] { return (1 == opened) && (1 == closed); }, 2000));

    // The one channel the connection may hold is free again, and a channel a stream registered is kept
    iINCStream wanted(iString("Wanted"), &client);
    ASSERT_TRUE(wanted.attach(iINCChannel::MODE_READ));
    EXPECT_TRUE(pumpUntil([&] { return iINCStream::STATE_ATTACHED == wanted.state(); }, 2000));
    pump(100);
    EXPECT_EQ(iINCStream::STATE_ATTACHED, wanted.state());
    EXPECT_EQ(2, opened);
    EXPECT_EQ(1, closed);
    client.close();
}

TEST_F(AdmissionRegression, StreamOpenAnsweredTooLateGivesItsChannelBack)
{
    FakeListener fake(path);
    ASSERT_GE(fake.fd, 0);
    iINCContextConfig impatient = clientConfig();
    impatient.setProtocolTimeoutMs(100);
    iINCContext client(iString("ImpatientClient"));
    client.setConfig(impatient);
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));

    RawPeer peer(fake.accept(2000));
    ASSERT_GE(peer.fd, 0);
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(peer.receive(INC_MSG_HANDSHAKE, message));
    ASSERT_TRUE(peer.send(serverHandshakeAck(message)));
    ASSERT_TRUE(pumpUntil([&] { return iINCContext::STATE_CONNECTED == client.state(); }, 2000));

    // The server grants the channel only once the stream gave up waiting for it
    iINCStream stream(iString("Impatient"), &client);
    ASSERT_TRUE(stream.attach(iINCChannel::MODE_READ));
    ASSERT_TRUE(peer.receive(INC_MSG_STREAM_OPEN, message));
    ASSERT_TRUE(pumpUntil([&] { return iINCStream::STATE_DETACHED == stream.state(); }, 2000));
    iINCMessage grant(INC_MSG_STREAM_OPEN_ACK, message.channelID(), message.sequenceNumber());
    grant.payload().putUint32(7);
    grant.payload().putBool(false);
    ASSERT_TRUE(peer.send(grant));

    ASSERT_TRUE(peer.receive(INC_MSG_STREAM_CLOSE, message));
    EXPECT_EQ(7u, message.channelID());
    client.close();
}

TEST_F(AdmissionRegression, StreamIsReportedClosedOnce)
{
    listen();
    int closed = 0;
    iObject::connect(&server, &iINCServer::streamClosed, &server, [&](iINCConnection*, xuint32) { ++closed; });
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Closer"));
    iINCMessage open(INC_MSG_STREAM_OPEN, 0, 2);
    open.payload().putString(iString("Stream"));
    open.payload().putUint32(iINCChannel::MODE_READ);
    open.payload().putBool(false);
    ASSERT_TRUE(peer.send(open));
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(peer.receive(INC_MSG_STREAM_OPEN_ACK, message));
    xuint32 channel = 0;
    ASSERT_TRUE(message.payload().getUint32(channel));

    // Every close is answered, but only the first of a channel the client had is reported
    const xuint32 closes[] = { channel, channel, channel + 1000 };
    for (xuint32 i = 0; i < sizeof(closes) / sizeof(closes[0]); ++i) {
        ASSERT_TRUE(peer.send(iINCMessage(INC_MSG_STREAM_CLOSE, closes[i], 3 + i)));
        ASSERT_TRUE(peer.receive(INC_MSG_STREAM_CLOSE_ACK, message));
        EXPECT_EQ(3 + i, message.sequenceNumber());
    }
    pump(50);
    EXPECT_EQ(1, closed);
}

TEST_F(AdmissionRegression, ClosingServerTellsClientsWhy)
{
    config.setEnableIOThread(true);
    listen();
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Bystander"));

    server.close();
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    ASSERT_TRUE(peer.receive(INC_MSG_BYEBYE_ACK, message));
    ASSERT_TRUE(parseByebye(message, byebye));
    EXPECT_EQ(INC_ERROR_DISCONNECTED, byebye.error);
    EXPECT_TRUE(peer.waitClosed());
}

TEST_F(AdmissionRegression, ListeningAgainFromACallbackStartsAFreshSession)
{
    listen();
    // The first client restarts the server from inside the supervisor that is still accepting it
    bool restarted = false;
    iObject observer;
    iObject::connect(&server, &iINCServer::clientConnected, &observer, [&](iINCConnection*) {
        if (restarted)
            return;
        restarted = true;
        server.close();
        EXPECT_EQ(INC_OK, server.listenOn(url(path)));
    });
    RawPeer first(path);
    ASSERT_TRUE(pumpUntil([&] { return restarted; }, 2000));
    EXPECT_TRUE(first.waitClosed());

    // What the old session counted stays with it
    RawPeer second(path);
    ASSERT_TRUE(second.handshake("Second"));
    const iString metrics = server.dumpMetrics();
    EXPECT_TRUE(metrics.contains(iLatin1StringView("pending stream/datagram=0/0 "))) << metrics.toUtf8().constData();
    EXPECT_TRUE(metrics.contains(iLatin1StringView("established stream/datagram=1/0 "))) << metrics.toUtf8().constData();
    EXPECT_TRUE(metrics.contains(iLatin1StringView("accepted=1 "))) << metrics.toUtf8().constData();
}

TEST_F(AdmissionRegression, RouterSaysNothingMoreOfAClientItsReadyHandlerClosed)
{
    listen();
    iINCRouter router(iString("ClosingRouter"));
    iINCServerConfig routerConfig;
    routerConfig.setEnableIOThread(false);
    routerConfig.setDisableSharedMemory(true);
    router.setConfig(routerConfig);
    router.addRoute(iString(".*"), url(path));
    const iByteArray routerPath = path + "-router";
    ::unlink(routerPath.constData());
    ASSERT_EQ(INC_OK, router.listenOn(url(routerPath)));

    // Without IO threads the handler runs while the router is still setting the bridge up
    std::string heard;
    iObject observer;
    iObject::connect(&router, &iINCServer::clientReady, &observer, [&](iINCConnection* conn) {
        heard += "ready ";
        conn->close();
    });
    iObject::connect(&router, &iINCServer::clientDisconnected, &observer, [&](iINCConnection*) { heard += "disconnected "; });
    iObject::connect(&router, &iINCRouter::upstreamConnected, &observer, [&](iINCConnection*, iString) { heard += "upstreamConnected "; });

    RawPeer client(routerPath);
    ASSERT_TRUE(client.sendHandshake("Client"));
    EXPECT_TRUE(client.waitClosed());
    pump(50);
    EXPECT_EQ("ready disconnected ", heard);
    router.close();
    ::unlink(routerPath.constData());
}

TEST_F(AdmissionRegression, ClientClosingOverDatagramsFreesItsSlotAtOnce)
{
    // clientTimeoutMs() stays at its default of a minute
    server.setConfig(config);
    const int port = listenOnUdp(server);
    ASSERT_GT(port, 0);

    iINCContext client(iString("DatagramClient"));
    client.setConfig(clientConfig());
    ASSERT_EQ(INC_OK, client.connectTo(iString::asprintf("udp://127.0.0.1:%d", port)));
    ASSERT_TRUE(pumpUntil([&] { return (iINCContext::STATE_CONNECTED == client.state()) && (1 == server.ready); }, 2000));

    client.close();
    EXPECT_TRUE(pumpUntil([&] { return 1 == server.disconnected; }, 1000));
}

TEST_F(AdmissionRegression, ByebyeBeforeTheHandshakeIsNoViolation)
{
    listen();
    RawPeer peer(path);
    ASSERT_GE(peer.fd, 0);
    iINCMessage bye(INC_MSG_BYEBYE, 0, 0);
    bye.payload().putInt32(INC_OK);
    ASSERT_TRUE(peer.send(bye));

    // Sequence 0 waits for no answer: closed at once, with nothing in return
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    EXPECT_FALSE(peer.receive(message, 1000));
    EXPECT_TRUE(peer.closed);
    EXPECT_TRUE(pumpUntil([&] { return 1 == server.disconnected; }, 1000));
    EXPECT_TRUE(server.dumpMetrics().contains(iLatin1StringView("protocolViolations=0 malformedRequests=0 unhandledMessages=0")));
}

TEST_F(AdmissionRegression, ClientByebyeIsAnswered)
{
    listen();
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Leaving"));
    iINCMessage bye(INC_MSG_BYEBYE, 0, 5);
    bye.payload().putInt32(INC_OK);
    ASSERT_TRUE(peer.send(bye));

    // Answered under its sequence, then closed
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(peer.receive(INC_MSG_BYEBYE_ACK, message));
    EXPECT_EQ(5u, message.sequenceNumber());
    EXPECT_TRUE(peer.waitClosed());
    EXPECT_TRUE(pumpUntil([&] { return 1 == server.disconnected; }, 1000));
}

TEST_F(AdmissionRegression, UnknownDatagramPeerMustOpenWithHandshake)
{
    server.setConfig(config);
    const int port = listenOnUdp(server);
    ASSERT_GT(port, 0);

    // An unanswered ping cannot be reflected at a spoofed sender, nor does it open a connection
    DatagramPeer first(port);
    iINCMessage reply(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(first.send(iINCMessage(INC_MSG_PING, 0, 1)));
    EXPECT_FALSE(first.receive(reply, 200));
    EXPECT_EQ(0, server.connected);
    ASSERT_TRUE(first.send(clientHandshake("DatagramClient")));
    ASSERT_TRUE(first.receive(reply));
    EXPECT_EQ(INC_MSG_HANDSHAKE_ACK, reply.type());

    DatagramPeer second(port);
    iINCMessage call(INC_MSG_METHOD_CALL, 0, 2);
    call.payload().putUint16(1);
    call.payload().putString(iString("anything"));
    call.payload().putBytes(iByteArray());
    ASSERT_TRUE(second.send(call));
    EXPECT_FALSE(second.receive(reply, 200));
    EXPECT_EQ(1, server.connected);
    EXPECT_TRUE(server.dumpMetrics().contains(iLatin1StringView("datagramsDropped=2")));
}

TEST_F(AdmissionRegression, RepeatedDatagramHandshakeGetsTheSameAnswer)
{
    server.setConfig(config);
    const int port = listenOnUdp(server);
    ASSERT_GT(port, 0);

    // The client lost the first answer and asks again
    DatagramPeer peer(port);
    iINCMessage first(INC_MSG_INVALID, 0, 0);
    iINCMessage second(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(peer.send(clientHandshake("Datagram", 1)));
    ASSERT_TRUE(peer.receive(first));
    ASSERT_TRUE(peer.send(clientHandshake("Datagram", 2)));
    ASSERT_TRUE(peer.receive(second));

    EXPECT_EQ(INC_MSG_HANDSHAKE_ACK, second.type());
    EXPECT_EQ(2u, second.sequenceNumber());
    EXPECT_EQ(first.payload().data(), second.payload().data());
    iINCHandshakeData answer;
    EXPECT_TRUE(iINCHandshake::deserializeHandshakeData(second.payload().data(), answer));
    pump(50);
    EXPECT_EQ(1, server.ready);
}

TEST_F(AdmissionRegression, RepeatedHandshakeEndsAStreamConnection)
{
    listen();
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Twice"));
    ASSERT_TRUE(peer.sendHandshake("Twice"));

    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    ASSERT_TRUE(peer.receive(INC_MSG_BYEBYE_ACK, message));
    ASSERT_TRUE(parseByebye(message, byebye));
    EXPECT_EQ(INC_ERROR_PROTOCOL_ERROR, byebye.error);
}

TEST_F(AdmissionRegression, RouterAppliesLimitsBeforeAcknowledging)
{
    listen();
    iINCRouter router(iString("AdmissionRouter"));
    iINCServerConfig routerConfig;
    routerConfig.setEnableIOThread(false);
    routerConfig.setDisableSharedMemory(true);
    routerConfig.setMaxConnections(1);
    router.setConfig(routerConfig);
    router.addRoute(iString(".*"), url(path));
    const iByteArray routerPath = path + "-router";
    ::unlink(routerPath.constData());
    ASSERT_EQ(INC_OK, router.listenOn(url(routerPath)));

    {
        RawPeer admitted(routerPath);
        RawPeer refused(routerPath);
        ASSERT_TRUE(admitted.handshake("Admitted"));
        ASSERT_TRUE(refused.sendHandshake("Refused"));

        iINCMessage message(INC_MSG_INVALID, 0, 0);
        Byebye byebye;
        ASSERT_TRUE(refused.receive(message));
        ASSERT_TRUE(parseByebye(message, byebye));
        EXPECT_EQ(INC_ERROR_TOO_MANY_CONNS, byebye.error);
        EXPECT_TRUE(refused.waitClosed());
    }
    router.close();
    ::unlink(routerPath.constData());
}

TEST_F(AdmissionRegression, RouterForwardsAnUpstreamRefusal)
{
    config.setMaxConnections(1);
    listen();
    RawPeer occupant(path);
    ASSERT_TRUE(occupant.handshake("Occupant"));

    iINCRouter router(iString("ForwardingRouter"));
    iINCServerConfig routerConfig;
    routerConfig.setEnableIOThread(false);
    routerConfig.setDisableSharedMemory(true);
    router.setConfig(routerConfig);
    router.addRoute(iString(".*"), url(path));
    const iByteArray routerPath = path + "-router";
    ::unlink(routerPath.constData());
    ASSERT_EQ(INC_OK, router.listenOn(url(routerPath)));

    {
        RawPeer routed(routerPath);
        ASSERT_TRUE(routed.sendHandshake("Routed"));
        iINCMessage message(INC_MSG_INVALID, 0, 0);
        Byebye byebye;
        ASSERT_TRUE(routed.receive(message));
        ASSERT_TRUE(parseByebye(message, byebye));
        EXPECT_EQ(INC_ERROR_TOO_MANY_CONNS, byebye.error);
        EXPECT_TRUE(routed.waitClosed());
    }
    // Passed on, the upstream's refusal is not taken for one of the router's, not even once the upstream hung up
    EXPECT_TRUE(router.dumpMetrics().contains(iLatin1StringView("handshakeFailures=0")));
    router.close();
    ::unlink(routerPath.constData());
}

TEST_F(AdmissionRegression, RouterPassesOnAnUpstreamRefusalItCannotAnswer)
{
    FakeListener upstream(path);
    ASSERT_GE(upstream.fd, 0);
    iINCRouter router(iString("AnsweringRouter"));
    iINCServerConfig routerConfig;
    routerConfig.setEnableIOThread(false);
    routerConfig.setDisableSharedMemory(true);
    router.setConfig(routerConfig);
    router.addRoute(iString(".*"), url(path));
    const iByteArray routerPath = path + "-router";
    ::unlink(routerPath.constData());
    ASSERT_EQ(INC_OK, router.listenOn(url(routerPath)));

    RawPeer routed(routerPath);
    ASSERT_TRUE(routed.sendHandshake("Routed"));
    {
        RawPeer peer(upstream.accept(2000));
        ASSERT_GE(peer.fd, 0);
        iINCMessage hello(INC_MSG_INVALID, 0, 0);
        ASSERT_TRUE(peer.receive(INC_MSG_HANDSHAKE, hello));
        // The upstream stops waiting for the router's answer before the router reads its BYEBYE
        iINCMessage byebye(INC_MSG_BYEBYE, 0, 7);
        byebye.payload().putInt32(INC_ERROR_PROTOCOL_MISMATCH);
        ASSERT_TRUE(peer.send(byebye));
    }

    // The client still learns the upstream's reason, in a BYEBYE of its own
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    ASSERT_TRUE(routed.receive(message));
    EXPECT_EQ(INC_MSG_BYEBYE, message.type());
    ASSERT_TRUE(parseByebye(message, byebye));
    EXPECT_EQ(INC_ERROR_PROTOCOL_MISMATCH, byebye.error);
    EXPECT_TRUE(router.dumpMetrics().contains(iLatin1StringView("handshakeFailures=0")));
    router.close();
    ::unlink(routerPath.constData());
}

TEST_F(AdmissionRegression, RouterTellsTheUpstreamWhenItsClientLeaves)
{
    // A datagram upstream has no other way to learn it before its client timeout
    server.setConfig(config);
    const int port = listenOnUdp(server);
    ASSERT_GT(port, 0);

    iINCRouter router(iString("LeavingRouter"));
    iINCServerConfig routerConfig;
    routerConfig.setEnableIOThread(false);
    routerConfig.setDisableSharedMemory(true);
    router.setConfig(routerConfig);
    router.addRoute(iString(".*"), iString::asprintf("udp://127.0.0.1:%d", port));
    const iByteArray routerPath = path + "-router";
    ::unlink(routerPath.constData());
    ASSERT_EQ(INC_OK, router.listenOn(url(routerPath)));

    {
        RawPeer routed(routerPath);
        ASSERT_TRUE(routed.handshake("Leaving"));
        ASSERT_TRUE(pumpUntil([&] { return 1 == server.ready; }, 2000));
    }
    EXPECT_TRUE(pumpUntil([&] { return 1 == server.disconnected; }, 1000));
    router.close();
    ::unlink(routerPath.constData());
}

TEST_F(AdmissionRegression, ClientComesBackAfterAByebye)
{
    FakeListener fake(path);
    ASSERT_GE(fake.fd, 0);
    iINCContext client(iString("PoliteClient"));
    iINCContextConfig politeConfig = clientConfig();
    politeConfig.setAutoReconnect(true);
    politeConfig.setMaxReconnectAttempts(3);
    politeConfig.setReconnectIntervalMs(10);
    politeConfig.setMaxReconnectIntervalMs(100);
    client.setConfig(politeConfig);
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));

    {
        RawPeer first(fake.accept(2000));
        ASSERT_GE(first.fd, 0);
        iINCMessage hello(INC_MSG_INVALID, 0, 0);
        ASSERT_TRUE(first.receive(INC_MSG_HANDSHAKE, hello));
        iINCMessage byebye(INC_MSG_BYEBYE, 0, 0);
        byebye.payload().putInt32(INC_ERROR_TOO_MANY_CONNS);
        ASSERT_TRUE(first.send(byebye));
    }

    // A full server is no final refusal, so the client tries again
    RawPeer retry(fake.accept(2000));
    EXPECT_GE(retry.fd, 0);
    client.close();
}

TEST_F(AdmissionRegression, SwitchingServersFromASlotIgnoresTheReplacedConnection)
{
    listen();
    iByteArray otherPath = path;
    otherPath.append("-other");
    ::unlink(otherPath.constData());
    AdmissionServer other;
    other.setConfig(config);
    ASSERT_EQ(INC_OK, other.listenOn(url(otherPath)));

    iINCContext client(iString("SwitchingClient"));
    iINCContextConfig switching = clientConfig();
    // Across the IO thread, events of the old connection may still wait in the queue
    switching.setEnableIOThread(true);
    client.setConfig(switching);
    int disconnects = 0;
    iObject::connect(&client, &iINCContext::disconnected, &client, [&]() {
        if (1 == ++disconnects)
            EXPECT_EQ(INC_OK, client.connectTo(url(otherPath)));
    });
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));
    ASSERT_TRUE(pumpUntil([&] { return iINCContext::STATE_CONNECTED == client.state(); }, 2000));

    // The BYEBYE and the end of the stream behind it are both queued before the context sees either
    server.close();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ASSERT_TRUE(pumpUntil([&] { return disconnects > 0; }, 2000));
    EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_CONNECTED == client.state(); }, 2000));
    pump(100);
    EXPECT_EQ(iINCContext::STATE_CONNECTED, client.state());
    EXPECT_EQ(1, disconnects);
    client.close();
    other.close();
    ::unlink(otherPath.constData());
}

TEST_F(AdmissionRegression, CloseBeatsAHandshakeAnswerStillQueued)
{
    // The server answers on its own thread while this one is busy
    config.setEnableIOThread(true);
    listen();
    iINCContext client(iString("HastyClient"));
    iINCContextConfig hasty = clientConfig();
    hasty.setEnableIOThread(true);
    client.setConfig(hasty);
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));
    // Nothing is pumped, so the answer reaches the client's IO thread and waits in this thread's queue
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    client.close();
    pump(100);
    EXPECT_EQ(iINCContext::STATE_TERMINATED, client.state());

    ASSERT_EQ(INC_OK, client.connectTo(url(path)));
    EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_CONNECTED == client.state(); }, 2000));
    client.close();
}

TEST_F(AdmissionRegression, ReconnectingFromASlotLeavesNoRetryBehind)
{
    listen();
    iByteArray fullPath = path;
    fullPath.append("-full");
    FakeListener full(fullPath);
    ASSERT_GE(full.fd, 0);
    iINCContext client(iString("SwitchingClient"));
    iINCContextConfig retrying = clientConfig();
    retrying.setAutoReconnect(true);
    retrying.setMaxReconnectAttempts(3);
    retrying.setReconnectIntervalMs(10);
    retrying.setMaxReconnectIntervalMs(100);
    client.setConfig(retrying);
    int disconnects = 0;
    iObject::connect(&client, &iINCContext::disconnected, &client, [&]() {
        if (1 == ++disconnects)
            EXPECT_EQ(INC_OK, client.connectTo(url(path)));
    });
    ASSERT_EQ(INC_OK, client.connectTo(url(fullPath)));
    RawPeer busy(full.accept(2000));
    ASSERT_GE(busy.fd, 0);
    iINCMessage hello(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(busy.receive(INC_MSG_HANDSHAKE, hello));

    // A full server keeps its end open, so nothing but the BYEBYE ends the first attempt
    WarningCounter retries("doConnect");
    iINCMessage byebye(INC_MSG_BYEBYE, 0, 0);
    byebye.payload().putInt32(INC_ERROR_TOO_MANY_CONNS);
    ASSERT_TRUE(busy.send(byebye));
    EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_CONNECTED == client.state(); }, 2000));
    // A retry the context scheduled itself would fire meanwhile and find the slot's attempt under way
    pump(300);
    EXPECT_EQ(0, retries.count);
    EXPECT_EQ(iINCContext::STATE_CONNECTED, client.state());
    client.close();
}

TEST_F(AdmissionRegression, ConnectTimeoutEndsAnUnansweredAttempt)
{
    // The kernel completes the connection, but nobody ever answers the handshake
    FakeListener fake(path);
    ASSERT_GE(fake.fd, 0);
    iINCContext client(iString("PatientClient"));
    iINCContextConfig patientConfig = clientConfig();
    patientConfig.setConnectTimeoutMs(300);
    client.setConfig(patientConfig);
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));
    EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_FAILED == client.state(); }, 2000));
}

TEST_F(AdmissionRegression, ClientThatGivesUpSaysByebye)
{
    FakeListener fake(path);
    ASSERT_GE(fake.fd, 0);
    iINCContext client(iString("PatientClient"));
    iINCContextConfig patientConfig = clientConfig();
    patientConfig.setConnectTimeoutMs(300);
    client.setConfig(patientConfig);
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));
    RawPeer accepted(fake.accept(2000));
    ASSERT_GE(accepted.fd, 0);

    // The handshake goes unanswered until the client gives up and says why
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    ASSERT_TRUE(accepted.receive(INC_MSG_BYEBYE_ACK, message));
    ASSERT_TRUE(parseByebye(message, byebye));
    EXPECT_EQ(INC_ERROR_TIMEOUT, byebye.error);
    EXPECT_TRUE(accepted.waitClosed());
    EXPECT_EQ(iINCContext::STATE_FAILED, client.state());
}

TEST_F(AdmissionRegression, RouterAnswersARepeatedDatagramHandshake)
{
    listen();
    iINCRouter router(iString("DatagramRouter"));
    iINCServerConfig routerConfig;
    routerConfig.setEnableIOThread(false);
    routerConfig.setDisableSharedMemory(true);
    router.setConfig(routerConfig);
    router.addRoute(iString(".*"), url(path));
    const int port = listenOnUdp(router);
    ASSERT_GT(port, 0);

    {
        DatagramPeer peer(port);
        iINCMessage first(INC_MSG_INVALID, 0, 0);
        iINCMessage second(INC_MSG_INVALID, 0, 0);
        ASSERT_TRUE(peer.send(clientHandshake("Routed", 1)));
        ASSERT_TRUE(peer.receive(first));
        ASSERT_EQ(INC_MSG_HANDSHAKE_ACK, first.type());
        ASSERT_TRUE(peer.send(clientHandshake("Routed", 2)));
        ASSERT_TRUE(peer.receive(second));

        EXPECT_EQ(INC_MSG_HANDSHAKE_ACK, second.type());
        EXPECT_EQ(2u, second.sequenceNumber());
        EXPECT_EQ(first.payload().data(), second.payload().data());
        EXPECT_EQ(1, server.ready);
    }
    router.close();
}

TEST_F(AdmissionRegression, ByebyeWaitsForTheClientsAnswer)
{
    config.setMaxConnections(1);
    // Passing while the server waits for the answers, the handshake deadline does not cut the wait short
    config.setHandshakeTimeoutMs(600);
    listen();
    RawPeer admitted(path);
    ASSERT_TRUE(admitted.handshake("Admitted"));

    // Both are refused; one answers the BYEBYE, the other one neither answers nor hangs up
    RawPeer polite(path);
    RawPeer stubborn(path);
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(polite.sendHandshake("Polite"));
    ASSERT_TRUE(polite.receive(INC_MSG_BYEBYE, message));
    const xuint32 politeSequence = message.sequenceNumber();
    EXPECT_NE(0u, politeSequence);
    ASSERT_TRUE(stubborn.sendHandshake("Stubborn"));
    ASSERT_TRUE(stubborn.receive(INC_MSG_BYEBYE, message));
    const auto refusedAt = std::chrono::steady_clock::now();

    // A FIN follows the BYEBYE, yet the server keeps reading, so late input neither fails nor resets
    ASSERT_TRUE(stubborn.waitClosed());
    const char late[] = "late";
    EXPECT_EQ(static_cast<ssize_t>(sizeof(late)), sendQuietly(stubborn.fd, late, sizeof(late)));
    pump(50);
    ASSERT_EQ(0, server.disconnected);

    // The answer closes the connection at once, while the other one is closed after a second
    ASSERT_TRUE(polite.send(iINCMessage(INC_MSG_BYEBYE_ACK, 0, politeSequence)));
    EXPECT_TRUE(pumpUntil([&] { return 1 == server.disconnected; }, 500));
    EXPECT_TRUE(pumpUntil([&] { return 2 == server.disconnected; }, 3000));
    EXPECT_GE(std::chrono::steady_clock::now() - refusedAt, std::chrono::milliseconds(800));
    EXPECT_TRUE(server.dumpMetrics().contains(iLatin1StringView("handshakeTimeouts=0 ")));
}

TEST_F(AdmissionRegression, KeepaliveStopsOnceByebyeIsSaid)
{
    // A server says a graceful BYEBYE to an established client only as a router whose upstream is lost
    listen();
    iINCRouter router(iString("ProbingRouter"));
    iINCServerConfig routerConfig;
    routerConfig.setEnableIOThread(false);
    routerConfig.setDisableSharedMemory(true);
    routerConfig.setClientTimeoutMs(600);
    router.setConfig(routerConfig);
    router.addRoute(iString(".*"), url(path));
    const iByteArray routerPath = path + "-router";
    ::unlink(routerPath.constData());
    ASSERT_EQ(INC_OK, router.listenOn(url(routerPath)));

    RawPeer routed(routerPath);
    ASSERT_TRUE(routed.handshake("Routed"));
    ASSERT_TRUE(pumpUntil([&] { return 1 == server.ready; }, 2000));
    server.close();
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(routed.receive(INC_MSG_BYEBYE, message));

    // The client neither answers nor hangs up, and keepalive would have given it up before the
    // BYEBYE's own timeout ends it
    pump(1200);
    unsigned long long probes = 0;
    unsigned long long timeouts = 0;
    ASSERT_TRUE(metricPair(router.dumpMetrics(), "keepalive probes/timeouts=", probes, timeouts));
    EXPECT_EQ(0u, probes);
    EXPECT_EQ(0u, timeouts);
    router.close();
    ::unlink(routerPath.constData());
}

TEST_F(AdmissionRegression, ClientAnswersAByebye)
{
    // With an IO thread, as by default, the context answers on its own thread once that thread stopped
    const bool ioThreads[] = { false, true };
    for (size_t round = 0; round < sizeof(ioThreads) / sizeof(ioThreads[0]); ++round) {
        SCOPED_TRACE(round);
        FakeListener fake(path);
        ASSERT_GE(fake.fd, 0);
        iINCContextConfig answering = clientConfig();
        answering.setEnableIOThread(ioThreads[round]);
        iINCContext client(iString("AnsweringClient"));
        client.setConfig(answering);
        ASSERT_EQ(INC_OK, client.connectTo(url(path)));

        RawPeer peer(fake.accept(2000));
        ASSERT_GE(peer.fd, 0);
        iINCMessage message(INC_MSG_INVALID, 0, 0);
        ASSERT_TRUE(peer.receive(INC_MSG_HANDSHAKE, message));
        iINCMessage byebye(INC_MSG_BYEBYE, 0, 7);
        byebye.payload().putInt32(INC_ERROR_TOO_MANY_CONNS);
        ASSERT_TRUE(peer.send(byebye));

        // Answered under the BYEBYE's sequence, which is what the server waits for before it closes
        ASSERT_TRUE(peer.receive(INC_MSG_BYEBYE_ACK, message));
        EXPECT_EQ(7u, message.sequenceNumber());
        EXPECT_TRUE(peer.waitClosed());
        EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_FAILED == client.state(); }, 1000));
    }
}

TEST_F(AdmissionRegression, RefusalOutlastsAnAnswerThatCannotGoOut)
{
    FakeListener fake(path);
    ASSERT_GE(fake.fd, 0);
    iINCContext client(iString("LateReader"));
    iINCContextConfig retryingConfig = clientConfig();
    retryingConfig.setAutoReconnect(true);
    retryingConfig.setMaxReconnectAttempts(3);
    retryingConfig.setReconnectIntervalMs(10);
    retryingConfig.setMaxReconnectIntervalMs(20);
    client.setConfig(retryingConfig);
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));

    {
        RawPeer peer(fake.accept(2000));
        ASSERT_GE(peer.fd, 0);
        iINCMessage hello(INC_MSG_INVALID, 0, 0);
        ASSERT_TRUE(peer.receive(INC_MSG_HANDSHAKE, hello));
        // The server stops waiting for the answer before the client reads its BYEBYE, so answering fails
        iINCMessage byebye(INC_MSG_BYEBYE, 0, 7);
        byebye.payload().putInt32(INC_ERROR_PROTOCOL_MISMATCH);
        ASSERT_TRUE(peer.send(byebye));
    }

    // The refusal it carried still ends the retries
    EXPECT_LT(fake.accept(300), 0);
    EXPECT_EQ(iINCContext::STATE_FAILED, client.state());
}

TEST_F(AdmissionRegression, ConnectionThatSaidByebyeTakesNoMoreRequests)
{
    config.setMaxConnections(1);
    server.holdCalls = true;
    listen();
    RawPeer admitted(path);
    ASSERT_TRUE(admitted.handshake("Admitted"));

    // Refused, the client asks for more instead of answering the BYEBYE
    RawPeer refused(path);
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(refused.sendHandshake("Refused"));
    ASSERT_TRUE(refused.receive(INC_MSG_BYEBYE, message));
    iINCMessage call(INC_MSG_METHOD_CALL, 0, 2);
    call.payload().putUint16(1);
    call.payload().putString(iString("late"));
    call.payload().putBytes(iByteArray());
    ASSERT_TRUE(refused.send(call));
    pump(100);

    // The call never reaches the server's handler, and the wait goes on
    EXPECT_TRUE(server.heldCalls.empty());
    EXPECT_EQ(0, server.disconnected);
}

TEST_F(AdmissionRegression, PeerThatStopsReadingIsCutOff)
{
    config.setClientTimeoutMs(400);
    listen();
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Hoarder"));
    iINCMessage subscribe(INC_MSG_SUBSCRIBE, 0, 2);
    subscribe.payload().putString(iString("bulk.*"));
    iINCMessage reply(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(peer.send(subscribe));
    ASSERT_TRUE(peer.receive(INC_MSG_SUBSCRIBE_ACK, reply));

    // More than the socket buffers hold; the peer never reads again but keeps pinging
    const iByteArray chunk(60 * 1024, 'x');
    for (int i = 0; i < 32; ++i)
        server.broadcastEvent(iString("bulk.data"), 1, chunk);
    xuint32 sequence = 3;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while ((0 == server.disconnected) && (std::chrono::steady_clock::now() < until)) {
        const iByteArray ping = frame(iINCMessage(INC_MSG_PING, 0, sequence++));
        sendQuietly(peer.fd, ping.constData(), ping.size());
        pump(50);
    }

    EXPECT_EQ(1, server.disconnected);
    const iString metrics = server.dumpMetrics();
    EXPECT_TRUE(metrics.contains(iLatin1StringView("writeStalls=1"))) << metrics.toUtf8().constData();
    unsigned long long probes = 0;
    unsigned long long timeouts = 0;
    ASSERT_TRUE(metricPair(metrics, "keepalive probes/timeouts=", probes, timeouts));
    EXPECT_EQ(0u, timeouts);
}

TEST_F(AdmissionRegression, IncompatibleClientLearnsWhy)
{
    listen();
    RawPeer peer(path);
    ASSERT_TRUE(peer.send(clientHandshake("Future", 1, 99)));

    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    ASSERT_TRUE(peer.receive(INC_MSG_BYEBYE, message));
    ASSERT_TRUE(parseByebye(message, byebye));
    EXPECT_EQ(INC_ERROR_PROTOCOL_MISMATCH, byebye.error);
    EXPECT_TRUE(server.dumpMetrics().contains(iLatin1StringView("handshakeFailures=1")));
}

TEST_F(AdmissionRegression, FinalRefusalStopsReconnecting)
{
    FakeListener fake(path);
    ASSERT_GE(fake.fd, 0);
    iINCContext client(iString("OutdatedClient"));
    iINCContextConfig retryingConfig = clientConfig();
    retryingConfig.setAutoReconnect(true);
    retryingConfig.setMaxReconnectAttempts(5);
    retryingConfig.setReconnectIntervalMs(10);
    retryingConfig.setMaxReconnectIntervalMs(20);
    client.setConfig(retryingConfig);
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));

    {
        RawPeer first(fake.accept(2000));
        ASSERT_GE(first.fd, 0);
        iINCMessage hello(INC_MSG_INVALID, 0, 0);
        ASSERT_TRUE(first.receive(INC_MSG_HANDSHAKE, hello));
        iINCMessage byebye(INC_MSG_BYEBYE, 0, 0);
        byebye.payload().putInt32(INC_ERROR_PROTOCOL_MISMATCH);
        ASSERT_TRUE(first.send(byebye));
        EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_FAILED == client.state(); }, 1000));
    }

    // Retrying cannot change the answer, so no new attempt comes
    EXPECT_LT(fake.accept(300), 0);
    EXPECT_EQ(iINCContext::STATE_FAILED, client.state());
}

TEST_F(AdmissionRegression, FinalRefusalOutlastsALargerRetryLimit)
{
    FakeListener fake(path);
    ASSERT_GE(fake.fd, 0);
    iINCContextConfig retryingConfig = clientConfig();
    retryingConfig.setAutoReconnect(true);
    retryingConfig.setMaxReconnectAttempts(2);
    retryingConfig.setReconnectIntervalMs(10);
    retryingConfig.setMaxReconnectIntervalMs(20);
    iINCContextConfig moreRetries = retryingConfig;
    moreRetries.setMaxReconnectAttempts(10);
    iINCContext client(iString("ReconfiguredClient"));
    client.setConfig(retryingConfig);
    // The application allows more retries as soon as it learns of the failure
    iObject::connect(&client, &iINCContext::stateChanged, &client, [&](iINCContext::State, iINCContext::State current) {
        if (iINCContext::STATE_FAILED == current) client.setConfig(moreRetries);
    });
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));

    {
        RawPeer first(fake.accept(2000));
        ASSERT_GE(first.fd, 0);
        iINCMessage hello(INC_MSG_INVALID, 0, 0);
        ASSERT_TRUE(first.receive(INC_MSG_HANDSHAKE, hello));
        iINCMessage byebye(INC_MSG_BYEBYE, 0, 0);
        byebye.payload().putInt32(INC_ERROR_PROTOCOL_MISMATCH);
        ASSERT_TRUE(first.send(byebye));
        EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_FAILED == client.state(); }, 1000));
    }

    // The refusal stays final under the new limit; only connectTo() starts over
    EXPECT_LT(fake.accept(300), 0);
    EXPECT_EQ(iINCContext::STATE_FAILED, client.state());
}

TEST_F(AdmissionRegression, AttemptEndsWithoutAConfiguredConnectTimeout)
{
    // The kernel completes the connection, but nobody ever answers the handshake
    FakeListener fake(path);
    ASSERT_GE(fake.fd, 0);
    iINCContext client(iString("UnboundedClient"));
    iINCContextConfig unboundedConfig = clientConfig();
    unboundedConfig.setConnectTimeoutMs(0);
    client.setConfig(unboundedConfig);
    ASSERT_EQ(INC_OK, client.connectTo(url(path)));
    EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_FAILED == client.state(); }, 5000));
}

TEST_F(AdmissionRegression, UnansweredCallStopsCountingAfterTheClientTimeout)
{
    config.setMaxPendingCallsPerConnection(1);
    config.setClientTimeoutMs(400);
    server.holdCalls = true;
    listen();
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Patient"));
    auto call = [&](xuint32 sequence) {
        iINCMessage request(INC_MSG_METHOD_CALL, 0, sequence);
        request.payload().putUint16(1);
        request.payload().putString(iString("dropped"));
        request.payload().putBytes(iByteArray());
        return peer.send(request);
    };

    iINCMessage reply(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(call(2));
    ASSERT_TRUE(call(3));
    ASSERT_TRUE(peer.receive(INC_MSG_METHOD_REPLY, reply));
    EXPECT_EQ(3u, reply.sequenceNumber());

    // The server never answers the first call; the client stays active while that call ages out
    xuint32 sequence = 100;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < until) {
        ASSERT_TRUE(peer.send(iINCMessage(INC_MSG_PING, 0, sequence++)));
        pump(100);
    }

    ASSERT_TRUE(call(4));
    EXPECT_FALSE(peer.receive(INC_MSG_METHOD_REPLY, reply, 200));
    EXPECT_EQ(2u, server.heldCalls.size());
}

TEST_F(AdmissionRegression, RepeatedCallRunsOnceAndIsAnsweredOnce)
{
    config.setMaxPendingCallsPerConnection(1);
    server.holdCalls = true;
    listen();
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Repeater"));
    auto call = [&](xuint32 sequence) {
        iINCMessage request(INC_MSG_METHOD_CALL, 0, sequence);
        request.payload().putUint16(1);
        request.payload().putString(iString("slow"));
        request.payload().putBytes(iByteArray());
        return peer.send(request);
    };

    // Repeats of the waiting call are neither run again nor refused: its reply answers them
    for (int i = 0; i < 5; ++i)
        ASSERT_TRUE(call(2));
    iINCMessage reply(INC_MSG_INVALID, 0, 0);
    EXPECT_FALSE(peer.receive(INC_MSG_METHOD_REPLY, reply, 200));
    EXPECT_EQ(1u, server.heldCalls.size());
    EXPECT_TRUE(server.dumpMetrics().contains(iLatin1StringView("calls=0/0/0 repeatedCalls=4")));

    server.sendMethodReply(server.heldCalls[0].first, server.heldCalls[0].second, INC_OK, iByteArray());
    ASSERT_TRUE(peer.receive(INC_MSG_METHOD_REPLY, reply));
    EXPECT_EQ(2u, reply.sequenceNumber());
    EXPECT_FALSE(peer.receive(INC_MSG_METHOD_REPLY, reply, 200));
}

TEST_F(AdmissionRegression, FinalRefusalStillTriesTheRouterOnce)
{
    FakeListener direct(path);
    const iByteArray routerPath = path + "-router";
    FakeListener router(routerPath);
    ASSERT_GE(direct.fd, 0);
    ASSERT_GE(router.fd, 0);
    iINCContext client(iString("RoutedClient"));
    iINCContextConfig retryingConfig = clientConfig();
    retryingConfig.setAutoReconnect(true);
    retryingConfig.setMaxReconnectAttempts(5);
    retryingConfig.setReconnectIntervalMs(10);
    retryingConfig.setMaxReconnectIntervalMs(20);
    client.setConfig(retryingConfig);
    ASSERT_EQ(INC_OK, client.connectTo(url(path), url(routerPath)));

    auto refuse = [&](FakeListener& listener, xint32 error) {
        RawPeer peer(listener.accept(2000));
        iINCMessage hello(INC_MSG_INVALID, 0, 0);
        iINCMessage byebye(INC_MSG_BYEBYE, 0, 0);
        byebye.payload().putInt32(error);
        return (peer.fd >= 0) && peer.receive(INC_MSG_HANDSHAKE, hello) && peer.send(byebye);
    };

    // The direct path refuses for good, yet the router given to connectTo() is still tried
    ASSERT_TRUE(refuse(direct, INC_ERROR_PROTOCOL_MISMATCH));
    ASSERT_TRUE(refuse(router, INC_ERROR_ACCESS_DENIED));
    EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_FAILED == client.state(); }, 1000));

    // Neither path is tried again
    EXPECT_LT(direct.accept(300), 0);
    EXPECT_LT(router.accept(10), 0);
    EXPECT_EQ(iINCContext::STATE_FAILED, client.state());
}

TEST_F(AdmissionRegression, RefusedDirectPathIsNotTriedAgain)
{
    FakeListener direct(path);
    const iByteArray routerPath = path + "-router";
    FakeListener router(routerPath);
    ASSERT_GE(direct.fd, 0);
    ASSERT_GE(router.fd, 0);
    iINCContext client(iString("RoutedClient"));
    iINCContextConfig retryingConfig = clientConfig();
    retryingConfig.setAutoReconnect(true);
    retryingConfig.setMaxReconnectAttempts(5);
    retryingConfig.setReconnectIntervalMs(10);
    retryingConfig.setMaxReconnectIntervalMs(20);
    client.setConfig(retryingConfig);
    ASSERT_EQ(INC_OK, client.connectTo(url(path), url(routerPath)));

    // Refused directly for good, then the router drops the attempt it got
    iINCMessage hello(INC_MSG_INVALID, 0, 0);
    {
        RawPeer peer(direct.accept(2000));
        iINCMessage byebye(INC_MSG_BYEBYE, 0, 0);
        byebye.payload().putInt32(INC_ERROR_PROTOCOL_MISMATCH);
        ASSERT_TRUE((peer.fd >= 0) && peer.receive(INC_MSG_HANDSHAKE, hello) && peer.send(byebye));
    }
    {
        RawPeer peer(router.accept(2000));
        ASSERT_TRUE((peer.fd >= 0) && peer.receive(INC_MSG_HANDSHAKE, hello));
    }

    // The retry goes through the router again
    RawPeer again(router.accept(2000));
    EXPECT_GE(again.fd, 0);
    EXPECT_LT(direct.accept(10), 0);
}

TEST_F(AdmissionRegression, RefusalFallsBackToTheRouterWithoutRetries)
{
    FakeListener direct(path);
    const iByteArray routerPath = path + "-router";
    FakeListener router(routerPath);
    ASSERT_GE(direct.fd, 0);
    ASSERT_GE(router.fd, 0);
    iINCContext client(iString("RoutedClient"));
    client.setConfig(clientConfig());
    ASSERT_EQ(INC_OK, client.connectTo(url(path), url(routerPath)));

    iINCMessage hello(INC_MSG_INVALID, 0, 0);
    {
        RawPeer peer(direct.accept(2000));
        iINCMessage byebye(INC_MSG_BYEBYE, 0, 0);
        byebye.payload().putInt32(INC_ERROR_PROTOCOL_MISMATCH);
        ASSERT_TRUE((peer.fd >= 0) && peer.receive(INC_MSG_HANDSHAKE, hello) && peer.send(byebye));
    }

    // No retries are configured, yet the router given to connectTo() gets its attempt, and nothing after it
    {
        RawPeer peer(router.accept(2000));
        ASSERT_TRUE((peer.fd >= 0) && peer.receive(INC_MSG_HANDSHAKE, hello));
    }
    EXPECT_TRUE(pumpUntil([&] { return iINCContext::STATE_FAILED == client.state(); }, 1000));
    EXPECT_LT(direct.accept(300), 0);
    EXPECT_LT(router.accept(10), 0);
}

TEST_F(AdmissionRegression, RouterEndsARequestBeforeTheHandshake)
{
    listen();
    iINCRouter router(iString("StrictRouter"));
    iINCServerConfig routerConfig;
    routerConfig.setEnableIOThread(false);
    routerConfig.setDisableSharedMemory(true);
    router.setConfig(routerConfig);
    router.addRoute(iString(".*"), url(path));
    const iByteArray routerPath = path + "-router";
    ::unlink(routerPath.constData());
    ASSERT_EQ(INC_OK, router.listenOn(url(routerPath)));

    {
        RawPeer peer(routerPath);
        iINCMessage call(INC_MSG_METHOD_CALL, 0, 1);
        call.payload().putUint16(1);
        call.payload().putString(iString("early"));
        call.payload().putBytes(iByteArray());
        ASSERT_TRUE(peer.send(call));

        iINCMessage message(INC_MSG_INVALID, 0, 0);
        Byebye byebye;
        ASSERT_TRUE(peer.receive(INC_MSG_BYEBYE_ACK, message));
        ASSERT_TRUE(parseByebye(message, byebye));
        EXPECT_EQ(INC_ERROR_PROTOCOL_ERROR, byebye.error);
        EXPECT_TRUE(router.dumpMetrics().contains(iLatin1StringView("protocolViolations=1")));
    }
    router.close();
    ::unlink(routerPath.constData());
}

TEST_F(AdmissionRegression, MalformedTrafficIsCountedWithoutEndingTheConnection)
{
    listen();
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Sloppy"));

    // Requests that do not parse, and a type the server does not handle
    xuint32 sequence = 2;
    ASSERT_TRUE(peer.send(iINCMessage(INC_MSG_METHOD_CALL, 0, sequence++)));
    ASSERT_TRUE(peer.send(iINCMessage(INC_MSG_SUBSCRIBE, 0, sequence++)));
    ASSERT_TRUE(peer.send(iINCMessage(INC_MSG_UNSUBSCRIBE, 0, sequence++)));
    ASSERT_TRUE(peer.send(iINCMessage(INC_MSG_STREAM_OPEN, 0, sequence++)));
    iINCMessage close(INC_MSG_STREAM_CLOSE, 0, sequence++);
    close.payload().putUint32(1);
    ASSERT_TRUE(peer.send(close));
    ASSERT_TRUE(peer.send(iINCMessage(static_cast<iINCMessageType>(30), 0, sequence++)));

    // Binary frames without a payload, with shared memory nobody negotiated, and for a channel that is not open
    ASSERT_TRUE(peer.send(iINCMessage(INC_MSG_BINARY_DATA, 0, sequence++)));
    iINCMessage shared(INC_MSG_BINARY_DATA, 0, sequence++);
    shared.setFlags(INC_MSG_FLAG_SHM_DATA);
    ASSERT_TRUE(peer.send(shared));
    iINCMessage stray(INC_MSG_BINARY_DATA, 42, sequence++);
    stray.payload().putInt64(0);
    stray.payload().putBytes(iByteArray("x", 1));
    ASSERT_TRUE(peer.send(stray));

    iINCMessage reply(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(peer.send(iINCMessage(INC_MSG_PING, 0, sequence)));
    ASSERT_TRUE(peer.receive(INC_MSG_PONG, reply));

    const iString metrics = server.dumpMetrics(true);
    EXPECT_TRUE(metrics.contains(iLatin1StringView("protocolViolations=0 malformedRequests=5 unhandledMessages=1")));
    unsigned long long invalid = 0;
    unsigned long long unknownChannel = 0;
    ASSERT_TRUE(metricPair(metrics, "binDropped invalid/unknownChannel=", invalid, unknownChannel));
    EXPECT_EQ(2u, invalid);
    EXPECT_EQ(1u, unknownChannel);
}

TEST_F(AdmissionRegression, BrokenFrameCountsAsAProtocolViolation)
{
    listen();
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Garbler"));

    const char garbage[sizeof(iINCMessageHeader)] = {0};
    ASSERT_EQ(static_cast<ssize_t>(sizeof(garbage)), ::send(peer.fd, garbage, sizeof(garbage), 0));
    EXPECT_TRUE(peer.waitClosed());
    EXPECT_TRUE(server.dumpMetrics().contains(iLatin1StringView("protocolViolations=1")));
}

TEST_F(AdmissionRegression, RouterCountsBridgesThatFailBeforeTheyAreUp)
{
    listen();
    const iByteArray deadPath = path + "-dead";
    FakeListener dead(deadPath);
    ASSERT_GE(dead.fd, 0);

    iINCRouter router(iString("CountingRouter"));
    iINCServerConfig routerConfig;
    routerConfig.setEnableIOThread(false);
    routerConfig.setDisableSharedMemory(true);
    router.setConfig(routerConfig);
    router.addRoute(iString(".*"), url(path));
    const iByteArray routerPath = path + "-router";
    ::unlink(routerPath.constData());
    ASSERT_EQ(INC_OK, router.listenOn(url(routerPath)));

    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    {
        // The client expects another server than the one the route leads to
        RawPeer misdirected(routerPath);
        ASSERT_TRUE(misdirected.send(clientHandshake("Misdirected", 1, 1, "Elsewhere")));
        ASSERT_TRUE(misdirected.receive(INC_MSG_BYEBYE, message));
        ASSERT_TRUE(parseByebye(message, byebye));
        EXPECT_EQ(INC_ERROR_SERVER_NOT_FOUND, byebye.error);
    }
    {
        // The upstream hangs up before it answers
        router.clearRoutes();
        router.addRoute(iString(".*"), url(deadPath));
        RawPeer stranded(routerPath);
        ASSERT_TRUE(stranded.sendHandshake("Stranded"));
        const int upstream = dead.accept(2000);
        ASSERT_GE(upstream, 0);
        ::close(upstream);
        ASSERT_TRUE(stranded.receive(INC_MSG_BYEBYE, message));
        ASSERT_TRUE(parseByebye(message, byebye));
        EXPECT_EQ(INC_ERROR_UPSTREAM_UNREACHABLE, byebye.error);
    }
    {
        // Nothing listens upstream, so connecting fails on the spot
        const iByteArray missingPath = path + "-missing";
        ::unlink(missingPath.constData());
        router.clearRoutes();
        router.addRoute(iString(".*"), url(missingPath));
        RawPeer orphaned(routerPath);
        ASSERT_TRUE(orphaned.sendHandshake("Orphaned"));
        ASSERT_TRUE(orphaned.receive(INC_MSG_BYEBYE, message));
        ASSERT_TRUE(parseByebye(message, byebye));
        EXPECT_EQ(INC_ERROR_UPSTREAM_UNREACHABLE, byebye.error);
    }
    EXPECT_TRUE(router.dumpMetrics().contains(iLatin1StringView("handshakeFailures=3")));
    router.close();
    ::unlink(routerPath.constData());
}

namespace {

/// Lives on the thread that made it; block() holds the thread it runs on until released, for two seconds at most
class Blocker : public iObject
{
    IX_OBJECT(Blocker)
public:
    void block()
    {
        entered = true;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!released && (std::chrono::steady_clock::now() < until))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        releasedInTime = released.load();
        done = true;
    }

    std::atomic<bool> entered{false};
    std::atomic<bool> released{false};
    std::atomic<bool> releasedInTime{false};
    std::atomic<bool> done{false};
};

/// Answers "thread" with the name of the IO thread running the call, "lookup" with whether
/// connection() finds the caller there, and "metrics" with dumpMetrics(); "keep" leaves a Blocker
/// on the IO thread. It counts the connections it tore down, and runs closeHook for those close()
/// tears down on the owner thread. While holdTeardown is set, tearing a connection down takes 300 ms,
/// at the end of which it notes what dumpMetrics() reports; while pumpTeardown is set, it runs the
/// event loop.
class PooledServer : public iINCServer
{
public:
    using iINCServer::broadcastEvent;

    PooledServer() : iINCServer(iString("Pooled")) {}

    std::atomic<Blocker*> keeper{nullptr};
    std::atomic<int> tornDownConnections{0};
    std::function<void()> closeHook;
    std::atomic<bool> holdTeardown{false};
    std::atomic<bool> pumpTeardown{false};
    std::atomic<bool> tornDown{false};
    iString teardownMetrics;

protected:
    void handleMethod(iINCConnection* conn, xuint32 seqNum, const iString& method, xuint16, const iByteArray&) override
    {
        iString answer = iThread::currentThread()->objectName();
        if (iString("lookup") == method)
            answer = iString((connection(conn->connectionId()) == conn) ? "found" : "missing");
        else if (iString("metrics") == method)
            answer = dumpMetrics();
        else if (iString("keep") == method)
            keeper = new Blocker;
        sendMethodReply(conn, seqNum, INC_OK, answer.toUtf8());
    }

    void handleBinaryData(iINCConnection*, xuint32, xuint32, bool, xint64, const iByteArray&) override {}

    void onConnectionClosed(iINCConnection*) override
    {
        ++tornDownConnections;
        // IO threads never touch the hook
        if ((iThread::currentThread() == thread()) && closeHook)
            closeHook();
        if (pumpTeardown)
            pump(50);
        if (!holdTeardown)
            return;

        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        teardownMetrics = dumpMetrics();
        tornDown = true;
    }
};

iINCMessage methodCall(const char* method, xuint32 sequence)
{
    iINCMessage request(INC_MSG_METHOD_CALL, 0, sequence);
    request.payload().putUint16(1);
    request.payload().putString(iString(method));
    request.payload().putBytes(iByteArray());
    return request;
}

/// Result of the next method reply, or a null array when none came or it carried an error
iByteArray methodResult(RawPeer& peer)
{
    iINCMessage reply(INC_MSG_INVALID, 0, 0);
    xint32 error = INC_ERROR_INTERNAL;
    iByteArray result;
    if (!peer.receive(INC_MSG_METHOD_REPLY, reply, 3000) || !reply.payload().getInt32(error)
        || (INC_OK != error) || !reply.payload().getBytes(result))
        return iByteArray();
    return result;
}

iByteArray call(RawPeer& peer, const char* method, xuint32 sequence)
{
    return peer.send(methodCall(method, sequence)) ? methodResult(peer) : iByteArray();
}

} // namespace

class ThreadPoolRegression : public ::testing::Test
{
protected:
    PooledServer server;
    iINCServerConfig config;
    iByteArray path;

    void SetUp() override
    {
        static int serial = 0;
        path = iString::asprintf("/tmp/ix-pool-%d-%d.sock", static_cast<int>(getpid()), ++serial).toUtf8();
        ::unlink(path.constData());
        config.setDisableSharedMemory(true);
        config.setIOThreadPoolSize(2);
        config.setClusterThreads(2);
        config.setClusterSpawnThreshold(1);
    }

    void TearDown() override
    {
        server.close();
        iCoreApplication::dispatchPostedEvents(nullptr, iEvent::DeferredDelete);
        ::unlink(path.constData());
    }

    iString url(const iByteArray& socketPath) const { return iString("unix://") + iString::fromUtf8(socketPath); }

    void listen(const iString& urls)
    {
        server.setConfig(config);
        ASSERT_EQ(INC_OK, server.listenOn(urls));
    }
};

TEST_F(ThreadPoolRegression, ListenerSpreadsItsConnectionsOverItsThreads)
{
    listen(url(path));
    RawPeer first(path);
    RawPeer second(path);
    ASSERT_TRUE(first.handshake("First"));
    ASSERT_TRUE(second.handshake("Second"));

    // The listener's own thread was busy with the first connection, so the second got a leased one
    EXPECT_STREQ("iINCServer.IOThread-Pooled", call(first, "thread", 2).constData());
    EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(second, "thread", 2).constData());
    EXPECT_STREQ("found", call(second, "lookup", 3).constData());
    const iString metrics = server.dumpMetrics();
    EXPECT_TRUE(metrics.contains(iLatin1StringView("connections=2 ioThreads active/idle=2/0"))) << metrics.toUtf8().constData();
}

TEST_F(ThreadPoolRegression, ListenersAcceptOnThreadsOfTheirOwn)
{
    config.setClusterThreads(1);
    const iByteArray otherPath = path + "-other";
    ::unlink(otherPath.constData());
    listen(url(path) + iString(";") + url(otherPath));

    RawPeer first(path);
    RawPeer second(otherPath);
    ASSERT_TRUE(first.handshake("First"));
    ASSERT_TRUE(second.handshake("Second"));
    EXPECT_STREQ("iINCServer.IOThread-Pooled", call(first, "thread", 2).constData());
    EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(second, "thread", 2).constData());
    server.close();
    ::unlink(otherPath.constData());
}

TEST_F(ThreadPoolRegression, LimitsHoldAcrossThreads)
{
    config.setIOThreadPoolSize(3);
    config.setClusterThreads(3);
    config.setMaxConnections(2);
    listen(url(path));

    // Each connection gets a thread of its own, and all of them count against the server's one limit
    RawPeer first(path);
    RawPeer second(path);
    RawPeer third(path);
    ASSERT_TRUE(first.handshake("First"));
    ASSERT_TRUE(second.handshake("Second"));
    ASSERT_TRUE(third.sendHandshake("Third"));
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    ASSERT_TRUE(third.receive(INC_MSG_BYEBYE, message));
    ASSERT_TRUE(parseByebye(message, byebye));
    EXPECT_EQ(INC_ERROR_TOO_MANY_CONNS, byebye.error);
    EXPECT_TRUE(third.waitClosed());
    EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(second, "thread", 2).constData());
}

TEST_F(ThreadPoolRegression, BroadcastReachesEveryThread)
{
    listen(url(path));
    RawPeer first(path);
    RawPeer second(path);
    RawPeer* peers[2] = { &first, &second };
    for (int i = 0; i < 2; ++i) {
        ASSERT_TRUE(peers[i]->handshake("Subscriber"));
        iINCMessage subscribe(INC_MSG_SUBSCRIBE, 0, 2);
        subscribe.payload().putString(iString("news.*"));
        iINCMessage ack(INC_MSG_INVALID, 0, 0);
        ASSERT_TRUE(peers[i]->send(subscribe));
        ASSERT_TRUE(peers[i]->receive(INC_MSG_SUBSCRIBE_ACK, ack));
    }

    server.broadcastEvent(iString("news.flash"), 1, iByteArray("hello"));
    for (int i = 0; i < 2; ++i) {
        iINCMessage event(INC_MSG_INVALID, 0, 0);
        xuint16 version = 0;
        iString name;
        ASSERT_TRUE(peers[i]->receive(INC_MSG_EVENT, event)) << i;
        ASSERT_TRUE(event.payload().getUint16(version) && event.payload().getString(name));
        EXPECT_EQ(iString("news.flash"), name);
    }
}

TEST_F(ThreadPoolRegression, MetricsOnAnIOThreadWaitForNoOtherThread)
{
    listen(url(path));
    RawPeer first(path);
    RawPeer second(path);
    ASSERT_TRUE(first.handshake("First"));
    ASSERT_TRUE(second.handshake("Second"));

    // Both threads ask at once; waiting for each other would leave both stuck
    ASSERT_TRUE(first.send(methodCall("metrics", 2)));
    ASSERT_TRUE(second.send(methodCall("metrics", 2)));
    EXPECT_TRUE(methodResult(first).contains("INC Metrics"));
    EXPECT_TRUE(methodResult(second).contains("INC Metrics"));

    // The other thread's connections show up once it has published its counters
    xuint32 sequence = 3;
    EXPECT_TRUE(pumpUntil([&] { return call(first, "metrics", sequence++).contains("connections=2"); }, 3000));
}

TEST_F(ThreadPoolRegression, IdleThreadReturnsToThePoolAndEnds)
{
    config.setIOThreadIdleTimeoutMs(100);
    listen(url(path));
    {
        RawPeer first(path);
        RawPeer second(path);
        ASSERT_TRUE(first.handshake("First"));
        ASSERT_TRUE(second.handshake("Second"));
        // The handler on the leased thread leaves an object there, as an operation it kept would
        EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(second, "keep", 2).constData());
    }

    // Once the listener can do without its leased thread, the thread goes back to the pool and ends there
    EXPECT_TRUE(pumpUntil([&] { return server.dumpMetrics().contains(iLatin1StringView("connections=0 ioThreads active/idle=1/0")); }, 3000))
        << server.dumpMetrics().toUtf8().constData();

    // The next busy spell starts a thread again
    RawPeer third(path);
    RawPeer fourth(path);
    ASSERT_TRUE(third.handshake("Third"));
    ASSERT_TRUE(fourth.handshake("Fourth"));
    EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(fourth, "thread", 2).constData());

    // The object still finds the thread it lives on, which has ended; any thread may ask while it lives
    Blocker* keeper = server.keeper;
    ASSERT_NE(nullptr, keeper);
    iThread* ended = keeper->thread();
    ASSERT_NE(nullptr, ended);
    EXPECT_FALSE(ended->isRunning());
    ASSERT_TRUE(keeper->moveToThread(iThread::currentThread()));
    delete keeper;
    server.keeper = nullptr;
    pump(300);
}

TEST_F(ThreadPoolRegression, IdleThreadEndsWithoutTheOwnerWaitingForIt)
{
    config.setIOThreadIdleTimeoutMs(200);
    listen(url(path));
    {
        RawPeer first(path);
        RawPeer second(path);
        ASSERT_TRUE(first.handshake("First"));
        ASSERT_TRUE(second.handshake("Second"));
        EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(second, "keep", 2).constData());
    }
    ASSERT_TRUE(pumpUntil([&] { return server.dumpMetrics().contains(iLatin1StringView("connections=0 ioThreads active/idle=1/1")); }, 3000))
        << server.dumpMetrics().toUtf8().constData();

    // Back in the pool, the thread runs an object living on it, which holds it until this thread lets go
    Blocker* keeper = server.keeper;
    ASSERT_NE(nullptr, keeper);
    iObject::invokeMethod(keeper, &Blocker::block, iShell::QueuedConnection);
    ASSERT_TRUE(pumpUntil([&] { return keeper->entered.load(); }, 1000));

    // Its idle timeout passes meanwhile; the thread is asked to end without this one waiting for it
    pump(500);
    keeper->released = true;
    ASSERT_TRUE(pumpUntil([&] { return keeper->done.load(); }, 3000));
    EXPECT_TRUE(keeper->releasedInTime);
    EXPECT_TRUE(pumpUntil([&] { return server.dumpMetrics().contains(iLatin1StringView("connections=0 ioThreads active/idle=1/0")); }, 3000))
        << server.dumpMetrics().toUtf8().constData();

    ASSERT_TRUE(keeper->moveToThread(iThread::currentThread()));
    delete keeper;
    server.keeper = nullptr;
}

TEST_F(ThreadPoolRegression, LeasedThreadServesUntilItsLastConnectionIsTornDown)
{
    listen(url(path));
    RawPeer first(path);
    RawPeer second(path);
    ASSERT_TRUE(first.handshake("First"));
    ASSERT_TRUE(second.handshake("Second"));
    EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(second, "thread", 2).constData());
    ::close(first.fd);
    first.fd = -1;
    ASSERT_TRUE(pumpUntil([&] { return server.dumpMetrics().contains(iLatin1StringView("connections=1 ioThreads")); }, 3000))
        << server.dumpMetrics().toUtf8().constData();

    // While the leased thread tears its last connection down, the listener cannot have it back yet
    server.holdTeardown = true;
    ::close(second.fd);
    second.fd = -1;
    ASSERT_TRUE(pumpUntil([&] { return server.tornDown.load(); }, 3000));
    server.holdTeardown = false;
    EXPECT_TRUE(server.teardownMetrics.contains(iLatin1StringView("ioThreads active/idle=2/0")))
        << server.teardownMetrics.toUtf8().constData();
}

TEST_F(ThreadPoolRegression, LeasedThreadLeftWithoutConnectionsServesAnotherListener)
{
    config.setIOThreadPoolSize(3);
    const iByteArray otherPath = path + "-other";
    ::unlink(otherPath.constData());
    listen(url(path) + iString(";") + url(otherPath));

    // The first listener leases the one thread no listener accepts on
    RawPeer first(path);
    RawPeer second(path);
    ASSERT_TRUE(first.handshake("First"));
    ASSERT_TRUE(second.handshake("Second"));
    EXPECT_STREQ("iINCServer.IOThread-Pooled#2", call(second, "thread", 2).constData());

    // The connection still on the listener's own thread leaves the listener no thread to spare, but
    // the leased one serves nothing once its connection is gone, so it goes back to the pool anyway
    ::close(second.fd);
    second.fd = -1;
    EXPECT_TRUE(pumpUntil([&] { return server.dumpMetrics().contains(iLatin1StringView("connections=1 ioThreads active/idle=2/1")); }, 3000))
        << server.dumpMetrics().toUtf8().constData();

    // Where the other listener leases it once it gets busy
    RawPeer third(otherPath);
    RawPeer fourth(otherPath);
    ASSERT_TRUE(third.handshake("Third"));
    ASSERT_TRUE(fourth.handshake("Fourth"));
    EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(third, "thread", 2).constData());
    EXPECT_STREQ("iINCServer.IOThread-Pooled#2", call(fourth, "thread", 2).constData());
    server.close();
    ::unlink(otherPath.constData());
}

TEST_F(ThreadPoolRegression, ConnectionStillOnItsWayWhenTheServerClosesIsDropped)
{
    listen(url(path));
    RawPeer first(path);
    ASSERT_TRUE(first.handshake("First"));
    {
        RawPeer second(path);
        ASSERT_TRUE(second.handshake("Second"));
        EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(second, "keep", 2).constData());
    }
    ASSERT_TRUE(pumpUntil([&] { return server.dumpMetrics().contains(iLatin1StringView("connections=1 ioThreads active/idle=1/1")); }, 3000))
        << server.dumpMetrics().toUtf8().constData();

    // The listener leases the idle thread again for the next connection, which waits there while the thread is held
    Blocker* keeper = server.keeper;
    ASSERT_NE(nullptr, keeper);
    iObject::invokeMethod(keeper, &Blocker::block, iShell::QueuedConnection);
    ASSERT_TRUE(pumpUntil([&] { return keeper->entered.load(); }, 1000));
    RawPeer third(path);
    xuint32 sequence = 2;
    ASSERT_TRUE(pumpUntil([&] { return call(first, "metrics", sequence++).contains("accepted=3 "); }, 3000));

    // The thread ends before it takes the connection, which goes without being set up, even though
    // tearing the other connection down runs the event loop that what was posted to the thread moved to
    int connected = 0;
    iObject observer;
    iObject::connect(&server, &iINCServer::clientConnected, &observer, [&](iINCConnection*) { ++connected; });
    server.pumpTeardown = true;
    server.close();
    server.pumpTeardown = false;
    EXPECT_EQ(0, connected);
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    EXPECT_FALSE(third.receive(message, 500));
    EXPECT_TRUE(third.closed);

    ASSERT_TRUE(keeper->moveToThread(iThread::currentThread()));
    delete keeper;
    server.keeper = nullptr;
}

TEST_F(ThreadPoolRegression, QueuedSignalsEndWithTheSession)
{
    listen(url(path));
    int connected = 0;
    int ready = 0;
    int disconnected = 0;
    iObject observer;
    iObject::connect(&server, &iINCServer::clientConnected, &observer, [&](iINCConnection*) { ++connected; });
    iObject::connect(&server, &iINCServer::clientReady, &observer, [&](iINCConnection*) { ++ready; });
    iObject::connect(&server, &iINCServer::clientDisconnected, &observer, [&](iINCConnection*) { ++disconnected; });

    // A leased thread tells the owner thread on behalf of the same session as the listener's thread
    RawPeer first(path);
    RawPeer second(path);
    ASSERT_TRUE(first.handshake("First"));
    ASSERT_TRUE(second.handshake("Second"));
    EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(second, "thread", 2).constData());
    ASSERT_TRUE(pumpUntil([&] { return 2 == ready; }, 2000));
    EXPECT_EQ(2, connected);

    // While the owner thread runs no event loop, what the IO threads tell it waits in its queue
    RawPeer third(path);
    third.pumps = false;
    ASSERT_TRUE(third.handshake("Third"));
    ::close(first.fd);
    first.fd = -1;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!server.dumpMetrics().contains(iLatin1StringView("connections=2 ioThreads")) && (std::chrono::steady_clock::now() < until))
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_TRUE(server.dumpMetrics().contains(iLatin1StringView("connections=2 ioThreads")));

    // None of it is emitted once close() began, not even where tearing a connection down runs the event loop
    server.pumpTeardown = true;
    server.close();
    server.pumpTeardown = false;
    pump(100);
    EXPECT_EQ(2, connected);
    EXPECT_EQ(2, ready);
    EXPECT_EQ(0, disconnected);
}

TEST_F(ThreadPoolRegression, ConnectionHandedOverOnceTheServerStopsIsDropped)
{
    listen(url(path));
    RawPeer first(path);
    ASSERT_TRUE(first.handshake("First"));
    EXPECT_STREQ("iINCServer.IOThread-Pooled", call(first, "keep", 2).constData());
    Blocker* listening = server.keeper.exchange(nullptr);
    ASSERT_NE(nullptr, listening);
    {
        RawPeer second(path);
        ASSERT_TRUE(second.handshake("Second"));
        EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(second, "keep", 2).constData());
    }
    ASSERT_TRUE(pumpUntil([&] { return server.dumpMetrics().contains(iLatin1StringView("connections=1 ioThreads active/idle=1/1")); }, 3000))
        << server.dumpMetrics().toUtf8().constData();
    Blocker* leased = server.keeper.exchange(nullptr);
    ASSERT_NE(nullptr, leased);

    // The listener leases the idle thread again for the next connection, which waits there while the thread is held
    iObject::invokeMethod(leased, &Blocker::block, iShell::QueuedConnection);
    ASSERT_TRUE(pumpUntil([&] { return leased->entered.load(); }, 1000));
    RawPeer third(path);
    xuint32 sequence = 3;
    ASSERT_TRUE(pumpUntil([&] { return call(first, "metrics", sequence++).contains("accepted=3 "); }, 3000));

    // close() waits for the listener's thread, held as well, while the leased thread is let go and
    // finds the connection; it drops it, which the client sees as the end of the stream
    iObject::invokeMethod(listening, &Blocker::block, iShell::QueuedConnection);
    ASSERT_TRUE(pumpUntil([&] { return listening->entered.load(); }, 1000));
    std::atomic<bool> closing{false};
    std::thread releaser([&] {
        while (!closing)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        leased->released = true;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        char byte = 0;
        while ((0 != ::recv(third.fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT)) && (std::chrono::steady_clock::now() < until))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        listening->released = true;
    });
    const int tornDownBefore = server.tornDownConnections;
    closing = true;
    server.close();
    releaser.join();

    // Only the first connection was set up, so only it is torn down and told BYEBYE
    EXPECT_TRUE(leased->releasedInTime);
    EXPECT_TRUE(listening->releasedInTime);
    EXPECT_EQ(tornDownBefore + 1, server.tornDownConnections.load());
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    EXPECT_FALSE(third.receive(message, 500));
    EXPECT_TRUE(third.closed);

    ASSERT_TRUE(listening->moveToThread(iThread::currentThread()));
    ASSERT_TRUE(leased->moveToThread(iThread::currentThread()));
    delete listening;
    delete leased;
}

TEST_F(ThreadPoolRegression, HandlerCanNeitherCloseNorListenWhileTheServerCloses)
{
    listen(url(path));
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Peer"));

    // A handler that close() runs cannot start the next session under it
    const iByteArray nextPath = path + "-next";
    ::unlink(nextPath.constData());
    bool listeningInHandler = true;
    int relisten = INC_OK;
    server.closeHook = [&] {
        server.close();
        listeningInHandler = server.isListening();
        relisten = server.listenOn(url(nextPath));
    };
    server.close();
    server.closeHook = nullptr;
    EXPECT_FALSE(listeningInHandler);
    EXPECT_EQ(INC_ERROR_INVALID_STATE, relisten);
    EXPECT_FALSE(server.isListening());

    // Once close() returned, it can
    ASSERT_EQ(INC_OK, server.listenOn(url(nextPath)));
    RawPeer next(nextPath);
    EXPECT_TRUE(next.handshake("Next"));
    server.close();
    ::unlink(nextPath.constData());
}

TEST_F(ThreadPoolRegression, EndedThreadStaysWhileAnObjectLivesOnIt)
{
    listen(url(path));
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Keeper"));
    EXPECT_STREQ("iINCServer.IOThread-Pooled", call(peer, "keep", 2).constData());
    server.close();

    // Any thread may still ask the object for its thread, which ended with the server
    Blocker* keeper = server.keeper;
    ASSERT_NE(nullptr, keeper);
    iThread* ended = keeper->thread();
    ASSERT_NE(nullptr, ended);
    EXPECT_FALSE(ended->isRunning());

    // The thread goes as soon as nothing lives on it any more
    bool gone = false;
    iObject watcher;
    iObject::connect(ended, &iObject::destroyed, &watcher, [&](iObject*) { gone = true; }, iShell::DirectConnection);
    pump(100);
    EXPECT_FALSE(gone);
    ASSERT_TRUE(keeper->moveToThread(iThread::currentThread()));
    EXPECT_TRUE(gone);
    delete keeper;
    server.keeper = nullptr;
}

TEST_F(ThreadPoolRegression, RouterBridgesClientsOnSeveralThreads)
{
    listen(url(path));
    iINCRouter router(iString("PooledRouter"));
    router.setConfig(config);
    router.addRoute(iString(".*"), url(path));
    const iByteArray routerPath = path + "-router";
    ::unlink(routerPath.constData());
    ASSERT_EQ(INC_OK, router.listenOn(url(routerPath)));

    {
        // Each client is bridged on its own router thread, and reaches its own server thread
        RawPeer first(routerPath);
        RawPeer second(routerPath);
        ASSERT_TRUE(first.handshake("First"));
        ASSERT_TRUE(second.handshake("Second"));
        EXPECT_STREQ("iINCServer.IOThread-Pooled", call(first, "thread", 2).constData());
        EXPECT_STREQ("iINCServer.IOThread-Pooled#1", call(second, "thread", 2).constData());
        const iString metrics = router.dumpMetrics();
        EXPECT_TRUE(metrics.contains(iLatin1StringView("connections=2 ioThreads active/idle=2/0"))) << metrics.toUtf8().constData();
    }
    router.close();
    ::unlink(routerPath.constData());
}
