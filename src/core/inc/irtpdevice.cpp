/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    irtpdevice.cpp
/// @brief   RTP-over-UDP INC transport device implementation (multi-client).
/////////////////////////////////////////////////////////////////

#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <algorithm>
#include <cstring>
#include <netdb.h>
#include <net/if.h>
#include <ifaddrs.h>

#include <core/inc/iincerror.h>
#include <core/inc/iincmessage.h>
#include <core/kernel/ieventsource.h>
#include <core/kernel/ieventdispatcher.h>
#include <core/utils/ivarlengtharray.h>
#include <core/io/ilog.h>

#include "inc/irtpdevice.h"
#include "inc/irtpclientdevice.h"
#include "inc/iudpdevice.h"
#include "irtp.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

const char* iRtpDevice::SCHEME = "rtp";
// A source's stream is put back together up to this much, so a hostile one cannot exhaust memory
static const xsizetype kMaxReassemblyBytes = 16 * 1024 * 1024;

static bool sameHostAddress(const struct sockaddr* a, const struct sockaddr* b)
{
    if (!a || !b || a->sa_family != b->sa_family) return false;
    if (a->sa_family == AF_INET) {
        return reinterpret_cast<const struct sockaddr_in*>(a)->sin_addr.s_addr
            == reinterpret_cast<const struct sockaddr_in*>(b)->sin_addr.s_addr;
    }
    if (a->sa_family == AF_INET6) {
        return 0 == std::memcmp(&reinterpret_cast<const struct sockaddr_in6*>(a)->sin6_addr,
                                &reinterpret_cast<const struct sockaddr_in6*>(b)->sin6_addr,
                                sizeof(struct in6_addr));
    }
    return false;
}

/// @brief Name the interface that owns @a addr, if any.
static bool interfaceForAddress(const struct sockaddr* addr, char* out, xsizetype outLen)
{
    if (!addr || !out || outLen < 2) return false;
    struct ifaddrs* list = IX_NULLPTR;
    if (::getifaddrs(&list) != 0) return false;

    bool found = false;
    for (struct ifaddrs* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || !it->ifa_name) continue;
        if (!sameHostAddress(it->ifa_addr, addr)) continue;
        if (addr->sa_family == AF_INET6) {
            const unsigned int scope = reinterpret_cast<const struct sockaddr_in6*>(addr)->sin6_scope_id;
            if (scope && scope != ::if_nametoindex(it->ifa_name)) continue;
        }
        std::strncpy(out, it->ifa_name, outLen - 1);
        out[outLen - 1] = '\0';
        found = true;
        break;
    }
    ::freeifaddrs(list);
    return found;
}

/// @brief Internal EventSource for RTP transport monitoring (mirrors iUDPEventSource).
class iRtpEventSource : public iEventSource
{
public:
    iRtpEventSource(iRtpDevice* device, int priority = IX_PRIORITY_IO)
        : iEventSource(iLatin1StringView("iRtpEventSource"), priority)
        , m_device(device)
        , m_monitorEvents(0)
    {
        m_pollFd.fd = -1;
        m_pollFd.events = 0;
        m_pollFd.revents = 0;
        if (m_device && m_device->socketDescriptor() >= 0) {
            m_pollFd.fd = m_device->socketDescriptor();
        }
    }

    ~iRtpEventSource() {
        if (m_pollFd.events) {
            removePoll(&m_pollFd);
        }
    }

    iRtpDevice* rtpDevice() const { return m_device; }
    void invalidateDevice() { m_device = IX_NULLPTR; }

    void configEventAbility(bool read, bool write) {
        xint32 newEvents = 0;
        if (read)  newEvents |= IX_IO_IN;
        if (write) newEvents |= IX_IO_OUT;

        m_monitorEvents = newEvents;
        if (!newEvents && m_pollFd.events) {
            removePoll(&m_pollFd);
            m_pollFd.events = 0;
            return;
        }
        if (!m_pollFd.events && newEvents) {
            m_pollFd.events = newEvents;
            addPoll(&m_pollFd);
            return;
        }
        if (newEvents == m_pollFd.events) {
            return;
        }
        m_pollFd.events = newEvents;
        updatePoll(&m_pollFd);
    }

    bool prepare(xint64* timeout) IX_OVERRIDE { IX_UNUSED(timeout); return false; }

    bool check() IX_OVERRIDE {
        bool hasError = (m_pollFd.revents & (IX_IO_ERR | IX_IO_HUP)) != 0;
        return (m_pollFd.revents & m_pollFd.events) || hasError;
    }

    bool dispatch() IX_OVERRIDE {
        if (!isAttached()) return true;

        iRtpDevice* rtp = rtpDevice();
        if (!rtp) {
            detach();
            return true;
        }

        bool readReady  = (m_pollFd.revents & IX_IO_IN) != 0;
        bool writeReady = (m_pollFd.revents & IX_IO_OUT) != 0;
        bool hasError   = (m_pollFd.revents & IX_IO_ERR) != 0;
        m_pollFd.revents = 0;

        if (readReady) {
            rtp->processRx();
            if (!m_device) return true;
        }
        if (writeReady) {
            rtp->processTx();
            if (!m_device) return true;
        }
        if (hasError) {
            ilog_debug("[", rtp->peerAddress(), "] RTP socket error fd:", m_pollFd.fd);
            IEMIT rtp->errorOccurred(INC_ERROR_CHANNEL);
            return false;
        }
        return true;
    }

    iRtpDevice* m_device;
    iPollFD     m_pollFd;
    int         m_monitorEvents;
};

iRtpDevice::iRtpDevice(Role role, iObject* parent)
    : iINCDevice(role, parent)
    , m_sockfd(-1)
    , m_addrFamily(AF_INET)
    , m_isConnected(false)
    , m_peerPort(0)
    , m_localPort(0)
    , m_eventSource(IX_NULLPTR)
    , m_monitorEvents(0)
    , m_ssrc(iRtpRandom32())
    , m_txSeq(static_cast<xuint16>(iRtpRandom32()))
    , m_txTimestamp(iRtpRandom32())
    , m_maxPayload(1200)
{
}

iRtpDevice::~iRtpDevice()
{
    close();
}

int iRtpDevice::connectToHost(const iString& host, xuint16 port)
{
    if (isOpen() || m_sockfd >= 0) {
        ilog_warn("[", peerAddress(), "] Already connected or bound");
        return INC_ERROR_ALREADY_CONNECTED;
    }

    struct addrinfo hints, *addrResult = IX_NULLPTR;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;

    iString portStr = iString::number(port);
    int gai_err = ::getaddrinfo(host.toUtf8().constData(), portStr.toUtf8().constData(), &hints, &addrResult);
    if (gai_err != 0 || !addrResult) {
        ilog_error("[] Failed to resolve hostname:", host, " error:", gai_err);
        if (addrResult) ::freeaddrinfo(addrResult);
        return INC_ERROR_CONNECTION_FAILED;
    }

    m_addrFamily = addrResult->ai_family;
    if (!createSocket(m_addrFamily)) {
        ::freeaddrinfo(addrResult);
        return INC_ERROR_CONNECTION_FAILED;
    }
    setNonBlocking(true);

    int result = ::connect(m_sockfd, addrResult->ai_addr, addrResult->ai_addrlen);
    const int error = (result < 0) ? errno : 0;
    ::freeaddrinfo(addrResult);
    if (result < 0) {
        close();
        ilog_error("[] RTP connect to ", host, " failed:", error);
        return INC_ERROR_CONNECTION_FAILED;
    }

    m_isConnected = true;
    m_peerAddr = host;
    m_peerPort = port;
    updateLocalInfo();

    iIODevice::open(iIODevice::ReadWrite | iIODevice::Unbuffered);

    if (m_eventSource) {
        m_eventSource->detach();
        m_eventSource->deref();
        m_eventSource = IX_NULLPTR;
    }
    m_eventSource = new iRtpEventSource(this);
    configEventAbility(true, false);

    ilog_debug("[] RTP connected to ", host, ":", port);
    IEMIT connected();
    return INC_OK;
}

int iRtpDevice::bindOn(const iString& address, xuint16 port)
{
    if (isOpen() || m_sockfd >= 0) {
        ilog_warn("[", peerAddress(), "] Already bound");
        return INC_ERROR_INVALID_STATE;
    }

    struct addrinfo hints, *addrResult = IX_NULLPTR;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_PASSIVE;
    if (address == "0.0.0.0") hints.ai_family = AF_INET;
    if (address == "::") hints.ai_family = AF_INET6;

    iByteArray addressUtf8 = address.toUtf8();
    const char* bindAddr = IX_NULLPTR;
    if (!address.isEmpty() && address != "0.0.0.0" && address != "::") {
        bindAddr = addressUtf8.constData();
    }

    // `address` may name an interface ("eth0") instead of a local IP. That
    // serves every address on that interface while still pinning the socket to
    // it, which is what a host with one network per routing table needs.
    char ifname[IF_NAMESIZE] = {0};
    const bool explicitInterface = bindAddr && ::if_nametoindex(bindAddr) != 0;
    if (explicitInterface) {
        std::strncpy(ifname, bindAddr, sizeof(ifname) - 1);
        bindAddr = IX_NULLPTR;
    }

    iString portStr = iString::number(port);
    int rc = ::getaddrinfo(bindAddr, portStr.toUtf8().constData(), &hints, &addrResult);
    if (rc != 0 || !addrResult) {
        ilog_error("[] Failed to resolve bind address: ", address, " - ", rc);
        if (addrResult) ::freeaddrinfo(addrResult);
        return INC_ERROR_CONNECTION_FAILED;
    }

    // A concrete local address implies its interface, so derive the pin from it.
    if (!ifname[0] && bindAddr) {
        interfaceForAddress(addrResult->ai_addr, ifname, sizeof(ifname));
    }

    m_addrFamily = addrResult->ai_family;
    if (!createSocket(m_addrFamily)) {
        ::freeaddrinfo(addrResult);
        return INC_ERROR_CONNECTION_FAILED;
    }
    if (m_addrFamily == AF_INET6) {
        int no = 0;
        ::setsockopt(m_sockfd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no));
    }

    if (!bindToInterface(ifname) && explicitInterface) {
        ::freeaddrinfo(addrResult);
        close();
        return INC_ERROR_CONNECTION_FAILED;
    }

    if (::bind(m_sockfd, addrResult->ai_addr, addrResult->ai_addrlen) < 0) {
        ::freeaddrinfo(addrResult);
        close();
        ilog_error("[] RTP bind failed:", errno);
        return INC_ERROR_CONNECTION_FAILED;
    }
    ::freeaddrinfo(addrResult);

    setNonBlocking(true);
    updateLocalInfo();

    iIODevice::open(iIODevice::ReadWrite | iIODevice::Unbuffered);

    if (m_eventSource) {
        m_eventSource->detach();
        m_eventSource->deref();
        m_eventSource = IX_NULLPTR;
    }
    m_eventSource = new iRtpEventSource(this);
    configEventAbility(true, false);

    ilog_info("[] RTP bound to ", m_localAddr, ":", m_localPort);
    return INC_OK;
}

iString iRtpDevice::peerAddress(bool withScheme) const
{
    if (m_peerAddr.isEmpty()) {
        return "unknown";
    }
    iString addr = m_peerAddr + ":" + iString::number(m_peerPort);
    if (withScheme) {
        return iString(SCHEME) + "://" + addr;
    }
    return addr;
}

bool iRtpDevice::isLocal() const
{
    return m_peerAddr.startsWith("127.") || m_peerAddr == "::1";
}

xint64 iRtpDevice::bytesAvailable() const
{
    int available = 0;
    if (m_sockfd < 0 || ::ioctl(m_sockfd, FIONREAD, &available) < 0) {
        return 0;
    }
    return static_cast<xint64>(available);
}

iByteArray iRtpDevice::readData(xint64 maxlen, xint64* readErr)
{
    IX_UNUSED(maxlen);
    IX_ASSERT(0);
    if (readErr) *readErr = 0;
    return iByteArray();
}

xint64 iRtpDevice::writeData(const iByteArray& data)
{
    IX_UNUSED(data);
    IX_ASSERT(0);
    return -1;
}

xint64 iRtpDevice::sendDatagram(const struct iovec* iov, int count)
{
    struct msghdr msgh;
    std::memset(&msgh, 0, sizeof(msgh));
    msgh.msg_iov = const_cast<struct iovec*>(iov);
    msgh.msg_iovlen = count;

    struct sockaddr_storage ss;
    if (!m_isConnected) {
        bool v6 = m_peerAddr.contains(":");
        std::memset(&ss, 0, sizeof(ss));
        socklen_t slen;
        if (v6) {
            struct sockaddr_in6* s6 = reinterpret_cast<struct sockaddr_in6*>(&ss);
            s6->sin6_family = AF_INET6;
            s6->sin6_port = htons(m_peerPort);
            if (::inet_pton(AF_INET6, m_peerAddr.toUtf8().constData(), &s6->sin6_addr) != 1) return -1;
            slen = sizeof(struct sockaddr_in6);
        } else {
            struct sockaddr_in* s4 = reinterpret_cast<struct sockaddr_in*>(&ss);
            s4->sin_family = AF_INET;
            s4->sin_port = htons(m_peerPort);
            if (m_peerAddr.isEmpty() || ::inet_pton(AF_INET, m_peerAddr.toUtf8().constData(), &s4->sin_addr) != 1) return -1;
            slen = sizeof(struct sockaddr_in);
        }
        msgh.msg_name = &ss;
        msgh.msg_namelen = slen;
    }

    const ssize_t n = ::sendmsg(m_sockfd, &msgh, 0);
    if (n >= 0) return static_cast<xint64>(n);
    const int error = errno;
    if (error == EAGAIN || error == EWOULDBLOCK) return 0;
    ilog_debug("[", peerAddress(), "] RTP send failed:", error);
    return -1;
}

xint64 iRtpDevice::sendToClient(const void* clientSockaddr, const struct iovec* iov, int count)
{
    const struct sockaddr_storage* ss = static_cast<const struct sockaddr_storage*>(clientSockaddr);
    struct msghdr msgh;
    std::memset(&msgh, 0, sizeof(msgh));
    msgh.msg_name = const_cast<struct sockaddr_storage*>(ss);
    msgh.msg_namelen = (ss->ss_family == AF_INET6) ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    msgh.msg_iov = const_cast<struct iovec*>(iov);
    msgh.msg_iovlen = count;
    const ssize_t n = ::sendmsg(m_sockfd, &msgh, 0);
    if (n >= 0) return static_cast<xint64>(n);
    const int error = errno;
    if (error == EAGAIN || error == EWOULDBLOCK) return 0;
    ilog_debug("[", peerAddress(), "] RTP sendToClient failed:", error);
    return -1;
}

void iRtpDevice::removeClient(iRtpClientDevice* client)
{
    for (ClientMap::iterator it = m_addrToChannel.begin(); it != m_addrToChannel.end(); ++it) {
        if (it->second == client) {
            m_addrToChannel.erase(it);
            break;
        }
    }
    eventAbilityUpdate();
}

xint64 iRtpDevice::sendFragments(Fragments& tx, const iINCMessage& msg, xuint32 ssrc, xuint16& seq,
                                 xuint32& timestamp, const void* client)
{
    const iINCMessageHeader header = msg.header();
    const iByteArray& payload = msg.payload().data();
    const xsizetype headerSize = static_cast<xsizetype>(sizeof(header));
    const xsizetype total = headerSize + payload.size();
    // Only the message in progress resumes; another one, which a caller can only pass after closing
    // the device, starts over rather than be read from an offset into a message it is not
    if (tx.active && ((tx.total != total) || (tx.message != msg.sequenceNumber())))
        tx.active = false;
    if (!tx.active) {
        tx.offset = 0;
        tx.total = total;
        tx.message = msg.sequenceNumber();
        tx.maxPayload = (m_maxPayload > 0) ? m_maxPayload : 1200;
        tx.timestamp = timestamp++;
        tx.seq = seq;
        // All of its sequence numbers are taken now, so a fragment sent again keeps its own
        seq = static_cast<xuint16>(seq + (tx.total + tx.maxPayload - 1) / tx.maxPayload);
        tx.active = true;
    }

    while (tx.offset < tx.total) {
        const xsizetype end = std::min(tx.offset + tx.maxPayload, tx.total);
        iRtpHeader rh;
        rh.payloadType = 96;
        rh.sequenceNumber = tx.seq;
        rh.timestamp = tx.timestamp;
        rh.ssrc = ssrc;
        rh.marker = (end == tx.total);

        // The fragment's share of [INC header][payload] goes out where it lies, behind its RTP header
        char rtpHeader[iRtpPacket::MaxHeaderSize];
        struct iovec iov[3];
        int count = 0;
        iov[count].iov_base = rtpHeader;
        iov[count].iov_len = static_cast<size_t>(iRtpPacket::writeHeader(rh, rtpHeader));
        ++count;
        xsizetype from = tx.offset;
        if (from < headerSize) {
            const xsizetype part = std::min(end, headerSize) - from;
            iov[count].iov_base = const_cast<char*>(reinterpret_cast<const char*>(&header)) + from;
            iov[count].iov_len = static_cast<size_t>(part);
            ++count;
            from += part;
        }
        if (from < end) {
            iov[count].iov_base = const_cast<char*>(payload.constData()) + (from - headerSize);
            iov[count].iov_len = static_cast<size_t>(end - from);
            ++count;
        }

        const xint64 datagram = static_cast<xint64>(iov[0].iov_len) + (end - tx.offset);
        const xint64 sent = client ? sendToClient(client, iov, count) : sendDatagram(iov, count);
        if (sent == 0)
            return 0;
        if (sent != datagram) {
            tx.active = false;
            return -1;
        }
        tx.offset = end;
        tx.seq = static_cast<xuint16>(tx.seq + 1);
    }

    tx.active = false;
    return tx.total;
}

xint64 iRtpDevice::writeMessage(const iINCMessage& msg, xint64 offset)
{
    if (offset != 0) return -1;
    return sendFragments(m_tx, msg, m_ssrc, m_txSeq, m_txTimestamp, IX_NULLPTR);
}

void iRtpDevice::processTx()
{
    if (role() != ROLE_SERVER) {
        IEMIT bytesWritten(0);
        return;
    }
    std::vector<xuint64> ready;
    for (ClientMap::const_iterator it = m_addrToChannel.begin(); it != m_addrToChannel.end(); ++it) {
        if (it->second->eventAbility() & IX_IO_OUT)
            ready.push_back(it->first);
    }
    iRtpEventSource* source = static_cast<iRtpEventSource*>(m_eventSource);
    if (source) source->ref();
    for (size_t index = 0; index < ready.size(); ++index) {
        ClientMap::iterator it = m_addrToChannel.find(ready[index]);
        if (it != m_addrToChannel.end() && (it->second->eventAbility() & IX_IO_OUT)) {
            IEMIT it->second->bytesWritten(0);
            if (source && !source->rtpDevice()) break;
        }
    }
    if (source) source->deref();
}

void iRtpDevice::updatePeerFromRaw(const void* srcAddr)
{
    const struct sockaddr_storage* ss = static_cast<const struct sockaddr_storage*>(srcAddr);
    char buf[INET6_ADDRSTRLEN];
    std::memset(buf, 0, sizeof(buf));
    if (ss->ss_family == AF_INET) {
        const struct sockaddr_in* s4 = reinterpret_cast<const struct sockaddr_in*>(ss);
        ::inet_ntop(AF_INET, &s4->sin_addr, buf, sizeof(buf));
        m_peerAddr = iString::fromUtf8(iByteArray(buf));
        m_peerPort = ntohs(s4->sin_port);
    } else if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6* s6 = reinterpret_cast<const struct sockaddr_in6*>(ss);
        ::inet_ntop(AF_INET6, &s6->sin6_addr, buf, sizeof(buf));
        m_peerAddr = iString::fromUtf8(iByteArray(buf));
        m_peerPort = ntohs(s6->sin6_port);
    }
}

iRtpReassembler::iRtpReassembler()
    : m_timestamp(0)
    , m_expectSeq(0)
    , m_have(false)
{
}

void iRtpReassembler::reset()
{
    m_accum = iByteArray();
    m_have = false;
}

bool iRtpReassembler::add(const iRtpHeader& header, const char* data, xsizetype size, iINCMessage* msg)
{
    if (!m_have || (header.timestamp != m_timestamp)) {
        m_accum = iByteArray();
        m_timestamp = header.timestamp;
        m_expectSeq = header.sequenceNumber;
        m_have = true;
    }
    if ((header.sequenceNumber != m_expectSeq) || (m_accum.size() + size > kMaxReassemblyBytes)) {
        reset();
        return false;
    }
    m_expectSeq = static_cast<xuint16>(header.sequenceNumber + 1);

    // Once the INC header is in, the message gets a buffer of exactly its size; one claiming more than
    // a message may carry grows as its fragments come
    const xsizetype headerSize = static_cast<xsizetype>(sizeof(iINCMessageHeader));
    const xsizetype held = m_accum.size();
    if ((held < headerSize) && (held + size >= headerSize)) {
        iINCMessageHeader incHeader;
        if (held > 0)
            std::memcpy(&incHeader, m_accum.constData(), static_cast<size_t>(held));
        std::memcpy(reinterpret_cast<char*>(&incHeader) + held, data, static_cast<size_t>(headerSize - held));
        if ((iINCMessageHeader::MAGIC == incHeader.magic)
            && (incHeader.length <= static_cast<xuint32>(iINCMessageHeader::MAX_MESSAGE_SIZE)))
            m_accum.reserve(headerSize + static_cast<xsizetype>(incHeader.length));
    }
    m_accum.append(iByteArrayView(data, size));
    if (!header.marker)
        return false;

    // Complete: the message's payload keeps the buffer
    iByteArray accum;
    accum.swap(m_accum);
    m_have = false;
    if (accum.size() < headerSize)
        return false;
    const xint32 payloadLength = msg->parseHeader(iByteArrayView(accum.constData(), headerSize));
    if ((payloadLength < 0) || (accum.size() < headerSize + payloadLength))
        return false;
    msg->payload().setData(accum.mid(headerSize, payloadLength));
    return true;
}

void iRtpDevice::processRx()
{
    if (!m_eventSource) return;
    iRtpEventSource* source = static_cast<iRtpEventSource*>(m_eventSource);
    source->ref();

    static const int MAX_BATCH = 256;
    // Size for the largest possible UDP datagram so a large fragment is never
    // silently truncated by recvfrom (the sender's max payload is configurable).
    // Allocated once and exactly: resize() alone would round the block up to the
    // next power of two.
    static const xsizetype BUFFER_SIZE = 65536;
    if (m_rxBuffer.isEmpty()) {
        m_rxBuffer.reserve(BUFFER_SIZE);
        m_rxBuffer.resize(BUFFER_SIZE);
    }
    char* buf = m_rxBuffer.data();

    for (int i = 0; i < MAX_BATCH; ++i) {
        struct sockaddr_storage src;
        socklen_t addrLen = sizeof(src);
        ssize_t n = ::recvfrom(m_sockfd, buf, static_cast<size_t>(BUFFER_SIZE), 0,
                               reinterpret_cast<struct sockaddr*>(&src), &addrLen);
        if (n <= 0) {
            const int error = errno;
            const SocketFailure failure = (n < 0) ? classifySocketError(error) : FAILURE_RETRY;
            // A listener serves every peer, so one peer's ICMP error or a brief shortage must not stop it
            if ((FAILURE_RETRY != failure) && ((ROLE_SERVER != role()) || (FAILURE_FATAL == failure))) {
                ilog_debug("[", peerAddress(), "] RTP read failed:", error);
                IEMIT errorOccurred(INC_ERROR_DISCONNECTED);
            }
            break;
        }

        iRtpHeader rh;
        xsizetype offset = 0;
        xsizetype length = 0;
        if (!iRtpPacket::parse(buf, static_cast<xsizetype>(n), &rh, &offset, &length)) {
            continue;
        }
        const char* payload = buf + offset;

        if (role() != ROLE_SERVER) {
            // Client mode: reassemble on this device.
            iINCMessage msg(INC_MSG_INVALID, 0, 0);
            if (m_rx.add(rh, payload, length, &msg)) {
                IEMIT messageReceived(msg);
                if (!source->rtpDevice()) break;
            }
            continue;
        }

        // Server mode: route packet to the per-peer client device.
        xuint64 key = iUDPDevice::packAddrKey(src);
        ClientMap::iterator it = m_addrToChannel.find(key);
        if (it != m_addrToChannel.end()) {
            it->second->receivedPacket(rh, payload, length);
            if (!source->rtpDevice()) break;
            continue;
        }
        // A new peer's first fragment must carry the header of its handshake
        if (!acceptsNewPeer(payload, length))
            continue;

        // Kept apart before the peer is announced, whose receiver may run an event loop that receives again
        const iByteArray first(payload, length);
        iRtpClientDevice* nc = new iRtpClientDevice(this, src);
        m_addrToChannel[key] = nc;
        IEMIT newConnection(nc);
        if (!source->rtpDevice()) break;
        it = m_addrToChannel.find(key);
        if (it == m_addrToChannel.end() || it->second != nc) continue;
        nc->receivedPacket(rh, first.constData(), first.size());
        if (!source->rtpDevice()) break;
    }
    source->deref();
}

void iRtpDevice::close()
{
    if (m_eventSource) {
        static_cast<iRtpEventSource*>(m_eventSource)->invalidateDevice();
        m_eventSource->detach();
        m_eventSource->deref();
        m_eventSource = IX_NULLPTR;
    }
    if (m_sockfd >= 0) {
        ::close(m_sockfd);
        m_sockfd = -1;
    }

    closePeers();
    m_addrToChannel.clear();

    m_isConnected = false;
    m_tx = Fragments();
    m_peerAddr.clear();
    m_peerPort = 0;
    m_rx.reset();

    if (!isOpen()) {
        return;
    }
    iIODevice::close();
    IEMIT disconnected();
}

void iRtpDevice::closePeers()
{
    // Like a stream whose socket failed, each peer reports the loss and its owner closes it;
    // one the owner leaves open is closed here. An owner may close or delete any peer meanwhile,
    // which removes it from the table, so each one is looked up again before it is touched.
    iVarLengthArray<xuint64, 16> peers;
    for (ClientMap::const_iterator it = m_addrToChannel.begin(); it != m_addrToChannel.end(); ++it)
        peers.append(it->first);
    for (int i = 0; i < peers.size(); ++i) {
        ClientMap::const_iterator it = m_addrToChannel.find(peers[i]);
        if (it == m_addrToChannel.end()) continue;
        iRtpClientDevice* peer = it->second;
        IEMIT peer->errorOccurred(INC_ERROR_DISCONNECTED);
        if (m_addrToChannel.find(peers[i]) != m_addrToChannel.end())
            peer->close();
    }
}

// Android gives every network its own routing table and sends unmarked sockets
// to `unreachable`, so replying to a peer outside the default network fails
// with ENETUNREACH. Pinning the socket to an interface makes that interface's
// table apply.
bool iRtpDevice::bindToInterface(const char* ifname)
{
    if (!ifname || !*ifname) return true;
    int result = -1;
#ifdef SO_BINDTODEVICE
    result = ::setsockopt(m_sockfd, SOL_SOCKET, SO_BINDTODEVICE, ifname,
                         static_cast<socklen_t>(std::strlen(ifname) + 1));
#elif defined(IP_BOUND_IF) && defined(IPV6_BOUND_IF)
    const unsigned int interfaceIndex = ::if_nametoindex(ifname);
    if (!interfaceIndex) return false;
    const int level = m_addrFamily == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP;
    const int option = m_addrFamily == AF_INET6 ? IPV6_BOUND_IF : IP_BOUND_IF;
    result = ::setsockopt(m_sockfd, level, option, &interfaceIndex, sizeof(interfaceIndex));
#else
    errno = ENOTSUP;
#endif
    if (result == 0) return true;
    ilog_warn("[] RTP interface binding failed for ", ifname, ":", errno);
    return false;
}

bool iRtpDevice::startEventMonitoring(iEventDispatcher* dispatcher)
{
    if (!m_eventSource) {
        ilog_error("[", peerAddress(), "] No EventSource to start monitoring");
        return false;
    }
    return m_eventSource->attach(dispatcher ? dispatcher : iEventDispatcher::instance()) >= 0;
}

void iRtpDevice::configEventAbility(bool read, bool write)
{
    if (!m_eventSource) {
        ilog_warn("[", peerAddress(), "] No EventSource to configure");
        return;
    }
    m_monitorEvents = 0;
    if (read)  m_monitorEvents |= IX_IO_IN;
    if (write) m_monitorEvents |= IX_IO_OUT;
    eventAbilityUpdate();
}

void iRtpDevice::eventAbilityUpdate()
{
    if (!m_eventSource) return;

    int newEvents = m_monitorEvents;
    for (ClientMap::iterator it = m_addrToChannel.begin(); it != m_addrToChannel.end(); ++it) {
        newEvents |= it->second->eventAbility();
        if ((IX_IO_IN | IX_IO_OUT) == newEvents) {
            break;
        }
    }
    iRtpEventSource* src = static_cast<iRtpEventSource*>(m_eventSource);
    src->configEventAbility((newEvents & IX_IO_IN) != 0, (newEvents & IX_IO_OUT) != 0);
}

bool iRtpDevice::setNonBlocking(bool nonBlocking)
{
    if (m_sockfd < 0) return false;
    int flags = ::fcntl(m_sockfd, F_GETFL, 0);
    if (flags < 0) {
        ilog_error("fcntl F_GETFL failed:", errno);
        return false;
    }
    if (nonBlocking) flags |= O_NONBLOCK;
    else             flags &= ~O_NONBLOCK;
    if (::fcntl(m_sockfd, F_SETFL, flags) < 0) {
        ilog_error("fcntl F_SETFL failed:", errno);
        return false;
    }
    return true;
}

int iRtpDevice::getSocketError()
{
    if (m_sockfd < 0) return -1;
    int error = 0;
    socklen_t len = sizeof(error);
    if (::getsockopt(m_sockfd, SOL_SOCKET, SO_ERROR, &error, &len) < 0) {
        return errno;
    }
    return error;
}

bool iRtpDevice::createSocket(int family)
{
    m_sockfd = ::socket(family, SOCK_DGRAM, 0);
    if (m_sockfd < 0) {
        ilog_error("Failed to create RTP socket:", errno);
        return false;
    }
    setSocketOptions();
    return true;
}

bool iRtpDevice::setSocketOptions()
{
    int reuse = 1;
    if (::setsockopt(m_sockfd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
        ilog_warn("setsockopt SO_REUSEADDR failed:", errno);
    }

    // RTP streams can burst many UDP datagrams while reassembling a single INC
    // binary chunk. Request larger socket buffers; the kernel caps these by
    // net.core.rmem_max / net.core.wmem_max, so production deployments should
    // raise those sysctls as well.
    int bufferBytes = 4 * 1024 * 1024;
    if (::setsockopt(m_sockfd, SOL_SOCKET, SO_RCVBUF, &bufferBytes, sizeof(bufferBytes)) < 0) {
        ilog_warn("setsockopt SO_RCVBUF failed:", errno);
    }
    if (::setsockopt(m_sockfd, SOL_SOCKET, SO_SNDBUF, &bufferBytes, sizeof(bufferBytes)) < 0) {
        ilog_warn("setsockopt SO_SNDBUF failed:", errno);
    }
    return true;
}

void iRtpDevice::updateLocalInfo()
{
    if (m_sockfd < 0) return;
    struct sockaddr_storage localAddr;
    socklen_t addrLen = sizeof(localAddr);
    if (::getsockname(m_sockfd, reinterpret_cast<struct sockaddr*>(&localAddr), &addrLen) < 0) {
        ilog_warn("getsockname failed:", errno);
        return;
    }
    char buf[INET6_ADDRSTRLEN];
    std::memset(buf, 0, sizeof(buf));
    if (localAddr.ss_family == AF_INET) {
        struct sockaddr_in* s4 = reinterpret_cast<struct sockaddr_in*>(&localAddr);
        ::inet_ntop(AF_INET, &s4->sin_addr, buf, sizeof(buf));
        m_localAddr = iString::fromUtf8(iByteArray(buf));
        m_localPort = ntohs(s4->sin_port);
    } else if (localAddr.ss_family == AF_INET6) {
        struct sockaddr_in6* s6 = reinterpret_cast<struct sockaddr_in6*>(&localAddr);
        ::inet_ntop(AF_INET6, &s6->sin6_addr, buf, sizeof(buf));
        m_localAddr = iString::fromUtf8(iByteArray(buf));
        m_localPort = ntohs(s6->sin6_port);
    }
}

} // namespace iShell
