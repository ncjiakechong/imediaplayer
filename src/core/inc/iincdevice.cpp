/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincdevice.cpp
/// @brief   Base class for INC transport devices implementation
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <cstring>

#include "inc/iincdevice.h"

namespace iShell {

iINCDevice::iINCDevice(Role role, iObject *parent)
    : iIODevice(parent)
    , m_role(role)
    , m_trustedPeer(false)
    , m_handshakeRequired(false)
    , m_rejectedDatagrams(0)
{
}

iINCDevice::~iINCDevice()
{
}

iINCDevice::SocketFailure iINCDevice::classifySocketError(int error)
{
    switch (error) {
    case EAGAIN:
    #if EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:
    #endif
        return FAILURE_RETRY;

    // accept(2) reports the network errors of the dropped connection; the listener stays usable.
    case EINTR:
    case ECONNABORTED:
    case ECONNRESET:
    case ECONNREFUSED:
    case EPROTO:
    case EPERM:
    case ETIMEDOUT:
    case ENETDOWN:
    case ENETUNREACH:
    case EHOSTDOWN:
    case EHOSTUNREACH:
    case ENOPROTOOPT:
    case EOPNOTSUPP:
    #ifdef ENONET
    case ENONET:
    #endif
        return FAILURE_TRANSIENT;

    case EMFILE:
    case ENFILE:
    case ENOBUFS:
    case ENOMEM:
        return FAILURE_RESOURCE;

    default:
        return FAILURE_FATAL;
    }
}

void iINCDevice::setPeerIdentity(const iINCPeerKey& key, bool trusted)
{
    m_peerKey = key;
    m_trustedPeer = trusted;
}

void iINCDevice::setPeerIdentity(const struct sockaddr_storage& address)
{
    struct in_addr ipv4;
    if (AF_INET6 == address.ss_family) {
        const struct sockaddr_in6* ipv6 = reinterpret_cast<const struct sockaddr_in6*>(&address);
        if (!IN6_IS_ADDR_V4MAPPED(&ipv6->sin6_addr)) {
            xuint64 prefix = 0;
            for (int i = 0; i < 8; ++i)
                prefix = (prefix << 8) | ipv6->sin6_addr.s6_addr[i];
            setPeerIdentity(iINCPeerKey(iINCPeerKey::KIND_IPV6, prefix), IN6_IS_ADDR_LOOPBACK(&ipv6->sin6_addr));
            return;
        }

        // A dual-stack listener reports IPv4 peers as ::ffff:a.b.c.d
        std::memcpy(&ipv4, ipv6->sin6_addr.s6_addr + 12, sizeof(ipv4));
    } else if (AF_INET == address.ss_family) {
        ipv4 = reinterpret_cast<const struct sockaddr_in*>(&address)->sin_addr;
    } else {
        setPeerIdentity(iINCPeerKey(), false);
        return;
    }

    const xuint32 host = ntohl(ipv4.s_addr);
    setPeerIdentity(iINCPeerKey(iINCPeerKey::KIND_IPV4, host), (host >> 24) == 127);
}

bool iINCDevice::acceptsNewPeer(const char* data, xint64 size)
{
    if (!m_handshakeRequired)
        return true;

    iINCMessageHeader header;
    if (size >= static_cast<xint64>(sizeof(header))) {
        std::memcpy(&header, data, sizeof(header));
        if ((iINCMessageHeader::MAGIC == header.magic) && (INC_MSG_HANDSHAKE == header.type)
            && (header.length <= static_cast<xuint32>(iINCMessageHeader::MAX_MESSAGE_SIZE)))
            return true;
    }

    ++m_rejectedDatagrams;
    return false;
}

void iINCDevice::newConnection(iINCDevice* client) ISIGNAL(newConnection, client)

void iINCDevice::messageReceived(iINCMessage msg) ISIGNAL(messageReceived, msg)

void iINCDevice::connected() ISIGNAL(connected)

void iINCDevice::disconnected() ISIGNAL(disconnected)

void iINCDevice::errorOccurred(xint32 errorCode) ISIGNAL(errorOccurred, errorCode)

void iINCDevice::customer(xintptr action) ISIGNAL(customer, action)

} // namespace iShell
