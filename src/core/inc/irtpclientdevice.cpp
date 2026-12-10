/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    irtpclientdevice.cpp
/// @brief   Per-peer virtual RTP device implementation (server side).
/////////////////////////////////////////////////////////////////

#include <cstring>

#include <core/io/ilog.h>
#include <core/inc/iincmessage.h>

#include "core/kernel/ipoll.h"
#include "inc/irtpclientdevice.h"
#include "inc/irtpdevice.h"
#include "inc/iudpdevice.h"
#include "irtp.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

iRtpClientDevice::iRtpClientDevice(iRtpDevice* server, iObject* parent)
    : iINCDevice(ROLE_CLIENT, parent)
    , m_server(server)
    , m_addrKey(0)
    , m_monitorEvents(0)
    , m_ssrc(iRtpRandom32())
    , m_txSeq(static_cast<xuint16>(iRtpRandom32()))
    , m_txTimestamp(iRtpRandom32())
{
    std::memset(&m_clientAddr, 0, sizeof(m_clientAddr));
    iIODevice::open(iIODevice::ReadWrite | iIODevice::Unbuffered);
}

iRtpClientDevice::iRtpClientDevice(iRtpDevice* server, const struct sockaddr_storage& clientAddr, iObject* parent)
    : iINCDevice(ROLE_CLIENT, parent)
    , m_server(server)
    , m_clientAddr(clientAddr)
    , m_addrKey(iUDPDevice::packAddrKey(clientAddr))
    , m_monitorEvents(0)
    , m_ssrc(iRtpRandom32())
    , m_txSeq(static_cast<xuint16>(iRtpRandom32()))
    , m_txTimestamp(iRtpRandom32())
{
    setPeerIdentity(clientAddr);
    iIODevice::open(iIODevice::ReadWrite | iIODevice::Unbuffered);
}

iRtpClientDevice::~iRtpClientDevice()
{
    close();
}

void iRtpClientDevice::updateClientInfo(const struct sockaddr_storage& clientAddr)
{
    m_clientAddr = clientAddr;
    m_addrKey = iUDPDevice::packAddrKey(clientAddr);
    setPeerIdentity(clientAddr);
}

iString iRtpClientDevice::peerAddress(bool withScheme) const
{
    iString addrStr;
    xuint16 port = 0;
    iUDPDevice::addrToString(m_clientAddr, addrStr, port);
    iString addr = addrStr + ":" + iString::number(port);
    if (withScheme) {
        return iString(iRtpDevice::SCHEME) + "://" + addr;
    }
    return addr;
}

bool iRtpClientDevice::isLocal() const
{
    return iUDPDevice::isLoopback(m_clientAddr);
}

xint64 iRtpClientDevice::bytesAvailable() const
{
    IX_ASSERT(m_server);
    return m_server->bytesAvailable();
}

iByteArray iRtpClientDevice::readData(xint64 maxlen, xint64* readErr)
{
    IX_UNUSED(maxlen);
    IX_ASSERT(0);
    if (readErr) *readErr = 0;
    return iByteArray();
}

xint64 iRtpClientDevice::writeData(const iByteArray& data)
{
    IX_UNUSED(data);
    IX_ASSERT(0);
    return -1;
}

xint64 iRtpClientDevice::writeMessage(const iINCMessage& msg, xint64 offset)
{
    if (offset != 0) return -1;
    return m_server->sendFragments(m_tx, msg, m_ssrc, m_txSeq, m_txTimestamp, &m_clientAddr);
}

void iRtpClientDevice::receivedPacket(const iRtpHeader& header, const char* payload, xsizetype size)
{
    iINCMessage msg(INC_MSG_INVALID, 0, 0);
    if (m_rx.add(header, payload, size, &msg))
        IEMIT messageReceived(msg);
}

void iRtpClientDevice::close()
{
    if (!isOpen()) {
        return;
    }
    ilog_debug("[", peerAddress(), "] Closing RTP client device");
    if (m_server) {
        m_server->removeClient(this);
    }
    m_monitorEvents = 0;
    m_tx = iRtpDevice::Fragments();
    m_rx.reset();
    iIODevice::close();
    IEMIT disconnected();
}

bool iRtpClientDevice::startEventMonitoring(iEventDispatcher* dispatcher)
{
    IX_UNUSED(dispatcher);
    // Virtual device: events come from the parent server device.
    return true;
}

void iRtpClientDevice::configEventAbility(bool read, bool write)
{
    m_monitorEvents = 0;
    if (read)  m_monitorEvents |= IX_IO_IN;
    if (write) m_monitorEvents |= IX_IO_OUT;
    if (m_server) {
        m_server->eventAbilityUpdate();
    }
}

} // namespace iShell
