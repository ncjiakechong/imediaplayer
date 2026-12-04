/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    test_inc_admission.cpp
/// @brief   Connection admission, liveness and quota tests of the INC server and client
/////////////////////////////////////////////////////////////////
#include <gtest/gtest.h>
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

struct Byebye
{
    xint32 error = 0;
};

bool parseByebye(const iINCMessage& message, Byebye& byebye)
{
    return (INC_MSG_BYEBYE == message.type()) && message.payload().getInt32(byebye.error);
}

/// Reads a "key=first/second" counter pair from dumpMetrics()
bool metricPair(const iString& metrics, const char* key, unsigned long long& first, unsigned long long& second)
{
    const std::string text(metrics.toUtf8().constData());
    const size_t at = text.find(key);
    return (std::string::npos != at) && (2 == std::sscanf(text.c_str() + at + std::strlen(key), "%llu/%llu", &first, &second));
}

/// A peer that speaks raw INC frames over a stream socket, pumping the event loop while it waits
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
            iEventDispatcher::instance()->processEvents(iEventLoop::AllEvents);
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
    bool startEventMonitoring(iEventDispatcher*) override { return true; }
    void configEventAbility(bool read, bool) override { reading = read; }
    xint64 writeMessage(const iINCMessage&, xint64) override { return -1; }
    void close() override { closed = true; }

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
    Policy policy(testLimits());
    EXPECT_EQ(-1, policy.nextDeadline());
    ASSERT_EQ(Policy::ADMITTED, policy.accept(1, trusted(), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.accept(2, trusted(), 10 * MS));
    ASSERT_EQ(Policy::ADMITTED, policy.accept(3, trusted(), 20 * MS));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(2, trusted(), 50 * MS));
    EXPECT_EQ(100 * MS, policy.nextDeadline());

    // Traffic never extends a deadline, and an established connection has none
    std::vector<xuint32> expired;
    policy.takeExpired(99 * MS, expired);
    EXPECT_TRUE(expired.empty());
    policy.takeExpired(500 * MS, expired);
    EXPECT_EQ((std::vector<xuint32>{1, 3}), expired);
    EXPECT_EQ(0, policy.pendingCount(Policy::STREAM));
    EXPECT_EQ(1, policy.establishedCount(Policy::STREAM));
    EXPECT_EQ(-1, policy.nextDeadline());
}

TEST(INCAdmission, FullPendingTableRefusesUntilASlotFrees)
{
    Policy policy(testLimits());
    for (xuint32 id = 1; id <= 3; ++id)
        ASSERT_EQ(Policy::ADMITTED, policy.accept(id, trusted(), 0));
    EXPECT_TRUE(policy.isPendingFull(Policy::STREAM));
    EXPECT_EQ(Policy::REJECTED_PENDING_FULL, policy.accept(4, trusted(), 0));

    policy.remove(2);
    policy.remove(2);
    EXPECT_FALSE(policy.isPendingFull(Policy::STREAM));
    EXPECT_EQ(Policy::ADMITTED, policy.accept(4, trusted(), 0));
    EXPECT_EQ(3, policy.pendingPeak(Policy::STREAM));
}

TEST(INCAdmission, PerSourceLimitsSpareTrustedAndUnknownPeers)
{
    Policy::Limits limits = testLimits();
    limits.maxPending = 10;
    Policy policy(limits);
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
    Policy policy(limits);
    for (xuint32 id = 1; id <= 5; ++id)
        ASSERT_EQ(Policy::ADMITTED, policy.accept(id, user((id <= 3) ? 1001 : 1002), 0));

    EXPECT_EQ(Policy::ADMITTED, policy.establish(1, user(1001), 0));
    EXPECT_EQ(Policy::ADMITTED, policy.establish(2, user(1001), 0));
    EXPECT_EQ(Policy::REJECTED_ESTABLISHED_PER_SOURCE, policy.establish(3, user(1001), 0));
    EXPECT_FALSE(policy.isEstablished(3));
    EXPECT_EQ(Policy::ADMITTED, policy.establish(4, user(1002), 0));
    EXPECT_EQ(Policy::REJECTED_ESTABLISHED_FULL, policy.establish(5, user(1002), 0));

    policy.remove(1);
    EXPECT_EQ(Policy::ADMITTED, policy.establish(5, user(1002), 0));
    EXPECT_EQ(3, policy.establishedCount(Policy::STREAM));
    EXPECT_EQ(1, policy.pendingCount(Policy::STREAM));
}

TEST(INCAdmission, EstablishChargesTheSourceKnownAtHandshake)
{
    // Sources unknown at accept are charged as the handshake reports them
    Policy::Limits limits = testLimits();
    limits.maxEstablishedPerSource = 1;
    Policy policy(limits);
    ASSERT_EQ(Policy::ADMITTED, policy.accept(1, unknown(Policy::DATAGRAM), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.accept(2, unknown(Policy::DATAGRAM), 0));
    EXPECT_EQ(Policy::ADMITTED, policy.establish(1, ipv4("198.51.100.7", Policy::DATAGRAM), 0));
    EXPECT_EQ(Policy::REJECTED_ESTABLISHED_PER_SOURCE, policy.establish(2, ipv4("198.51.100.7", Policy::DATAGRAM), 0));
}

TEST(INCAdmission, DatagramPeersNeverTakeStreamCapacity)
{
    Policy::Limits limits = testLimits();
    limits.maxPending = 2;
    limits.maxEstablished = 2;
    limits.maxPendingPerSource = 1;
    Policy policy(limits);

    // Forged datagram sources fill their own pools, including the per-source count of a real client
    ASSERT_EQ(Policy::ADMITTED, policy.accept(1, ipv4("192.0.2.1", Policy::DATAGRAM), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.accept(2, ipv4("192.0.2.2", Policy::DATAGRAM), 0));
    EXPECT_TRUE(policy.isPendingFull(Policy::DATAGRAM));
    EXPECT_EQ(Policy::REJECTED_PENDING_FULL, policy.accept(3, ipv4("192.0.2.3", Policy::DATAGRAM), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(1, ipv4("192.0.2.1", Policy::DATAGRAM), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(2, ipv4("192.0.2.2", Policy::DATAGRAM), 0));

    EXPECT_FALSE(policy.isPendingFull(Policy::STREAM));
    EXPECT_EQ(Policy::ADMITTED, policy.accept(4, ipv4("192.0.2.1"), 0));
    EXPECT_EQ(Policy::ADMITTED, policy.establish(4, ipv4("192.0.2.1"), 0));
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
    Policy policy(limits);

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
    Policy policy(testLimits());
    ASSERT_EQ(Policy::ADMITTED, policy.accept(1, trusted(), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(1, trusted(), 0));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(1, 5, 0, 100 * MS));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(1, 5, 0, 500 * MS));
    EXPECT_EQ(Policy::PROBE, policy.checkLiveness(1, 5, 0, 600 * MS));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(1, 5, 0, 900 * MS));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(1, 6, 0, 1000 * MS));
    EXPECT_EQ(Policy::PROBE, policy.checkLiveness(1, 6, 0, 1500 * MS));
    EXPECT_EQ(Policy::DEAD, policy.checkLiveness(1, 6, 0, 2000 * MS));

    // A long gap between checks still asks once before giving up
    ASSERT_EQ(Policy::ADMITTED, policy.accept(2, trusted(), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(2, trusted(), 0));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(2, 1, 0, 0));
    EXPECT_EQ(Policy::PROBE, policy.checkLiveness(2, 1, 0, 5000 * MS));
    EXPECT_EQ(Policy::DEAD, policy.checkLiveness(2, 1, 0, 5100 * MS));
}

TEST(INCAdmission, StalledWritesEndTheConnection)
{
    Policy policy(testLimits());
    ASSERT_EQ(Policy::ADMITTED, policy.accept(1, trusted(), 0));
    ASSERT_EQ(Policy::ADMITTED, policy.establish(1, trusted(), 0));
    EXPECT_EQ(Policy::LIVE, policy.checkLiveness(1, 1, 100 * MS, 1099 * MS));
    // A peer that keeps sending but stopped reading is cut off as well
    EXPECT_EQ(Policy::STALLED, policy.checkLiveness(1, 2, 100 * MS, 1100 * MS));
}

TEST(INCAdmission, ProbeBudgetRefillsEverySecond)
{
    Policy policy(testLimits());
    ASSERT_EQ(Policy::ADMITTED, policy.accept(1, trusted(), 0));
    EXPECT_TRUE(policy.allowProbe(1, 0));
    EXPECT_TRUE(policy.allowProbe(1, 10 * MS));
    EXPECT_TRUE(policy.allowProbe(1, 20 * MS));
    EXPECT_FALSE(policy.allowProbe(1, 30 * MS));
    EXPECT_TRUE(policy.allowProbe(1, 1000 * MS));
}

TEST(INCSupervisor, RetiresFailedListenersAndReportsTheLast)
{
    StubListener first;
    StubListener second;
    std::vector<iINCDevice*> listeners;
    listeners.push_back(&first);
    listeners.push_back(&second);
    iINCSupervisor supervisor(iString("Stub"), 7, Policy::Limits(), listeners);
    int lost = 0;
    xuint32 lostSession = 0;
    iObject::connect(&supervisor, &iINCSupervisor::listenersLost, &supervisor, [&](xuint32 session, xint32) {
        ++lost;
        lostSession = session;
    });

    // Running out of descriptors pauses accepting for a while; it gives no listener up
    second.errorOccurred(INC_ERROR_RESOURCE_UNAVAILABLE);
    EXPECT_FALSE(second.closed);
    EXPECT_FALSE(first.reading);
    EXPECT_TRUE(pumpUntil([&] { return first.reading && second.reading; }, 1000));

    // A listener that fails for good is closed while the other one keeps serving
    first.errorOccurred(INC_ERROR_CONNECTION_FAILED);
    EXPECT_TRUE(first.closed);
    first.errorOccurred(INC_ERROR_CONNECTION_FAILED);
    EXPECT_EQ(0, lost);

    second.errorOccurred(INC_ERROR_CONNECTION_FAILED);
    EXPECT_TRUE(second.closed);
    EXPECT_EQ(1, lost);
    EXPECT_EQ(7u, lostSession);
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
    ASSERT_TRUE(silent.receive(INC_MSG_BYEBYE, message));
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
    ASSERT_TRUE(silent.receive(INC_MSG_BYEBYE, message, 3000));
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
    ASSERT_TRUE(peer.receive(INC_MSG_BYEBYE, message));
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

TEST_F(AdmissionRegression, ClosingServerTellsClientsWhy)
{
    config.setEnableIOThread(true);
    listen();
    RawPeer peer(path);
    ASSERT_TRUE(peer.handshake("Bystander"));

    server.close();
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    Byebye byebye;
    ASSERT_TRUE(peer.receive(INC_MSG_BYEBYE, message));
    ASSERT_TRUE(parseByebye(message, byebye));
    EXPECT_EQ(INC_ERROR_DISCONNECTED, byebye.error);
    EXPECT_TRUE(peer.waitClosed());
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

    // Closed at once, without a BYEBYE in return
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    EXPECT_FALSE(peer.receive(message, 1000));
    EXPECT_TRUE(peer.closed);
    EXPECT_TRUE(pumpUntil([&] { return 1 == server.disconnected; }, 1000));
    EXPECT_TRUE(server.dumpMetrics().contains(iLatin1StringView("protocolViolations=0 malformedRequests=0 unhandledMessages=0")));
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
    ASSERT_TRUE(peer.receive(INC_MSG_BYEBYE, message));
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
    ASSERT_TRUE(accepted.receive(INC_MSG_BYEBYE, message));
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

TEST_F(AdmissionRegression, ByebyeWaitsForTheClientToHangUp)
{
    config.setMaxConnections(1);
    listen();
    RawPeer admitted(path);
    ASSERT_TRUE(admitted.handshake("Admitted"));

    // Both are refused; one hangs up after the BYEBYE, the other one stays
    RawPeer polite(path);
    RawPeer stubborn(path);
    iINCMessage message(INC_MSG_INVALID, 0, 0);
    ASSERT_TRUE(polite.sendHandshake("Polite"));
    ASSERT_TRUE(polite.receive(INC_MSG_BYEBYE, message));
    ASSERT_TRUE(stubborn.sendHandshake("Stubborn"));
    ASSERT_TRUE(stubborn.receive(INC_MSG_BYEBYE, message));
    const auto refusedAt = std::chrono::steady_clock::now();

    // A FIN follows the BYEBYE, yet the server keeps reading, so late input neither fails nor resets
    EXPECT_TRUE(stubborn.waitClosed());
    const char late[] = "late";
    EXPECT_EQ(static_cast<ssize_t>(sizeof(late)), sendQuietly(stubborn.fd, late, sizeof(late)));
    pump(50);
    EXPECT_EQ(0, server.disconnected);

    ::close(polite.fd);
    polite.fd = -1;
    EXPECT_TRUE(pumpUntil([&] { return 1 == server.disconnected; }, 500));
    EXPECT_TRUE(pumpUntil([&] { return 2 == server.disconnected; }, 3000));
    EXPECT_GE(std::chrono::steady_clock::now() - refusedAt, std::chrono::milliseconds(800));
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
        ASSERT_TRUE(peer.receive(INC_MSG_BYEBYE, message));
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
