/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincconnection.cpp
/// @brief   Connection implementation
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include <limits>

#include <core/inc/iincconnection.h>
#include <core/inc/iincserver.h>
#include <core/inc/iincoperation.h>
#include <core/inc/iincmessage.h>
#include <core/inc/iincerror.h>
#include <core/kernel/ideadlinetimer.h>
#include <core/kernel/ievent.h>
#include <core/io/ilog.h>

#include "inc/iincdevice.h"
#include "inc/iincprotocol.h"
#include "inc/iinchandshake.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

/// How long a connection that said BYEBYE waits for its peer's answer
static const int BYEBYE_ANSWER_TIMEOUT_MS = 1000;

iINCChannel::iINCChannel(iObject* parent)
    : iObject(parent)
{
}

iINCChannel::iINCChannel(const iString& name, iObject* parent)
    : iObject(name, parent)
{
}

iINCChannel::~iINCChannel()
{   
}

iINCConnection::iINCConnection(iINCDevice* device, xuint32 connId)
    : m_protocol(new iINCProtocol(device, false, this))
    , m_supervisor(IX_NULLPTR)
    , m_bridge(IX_NULLPTR)
    , m_connId(connId)
    , m_peerProtocol(0)
    , m_handshake(IX_NULLPTR)
{
    // Forward signals to server for handling (connection does not process, only forwards)
    iObject::connect(device, &iINCDevice::errorOccurred, this, &iINCConnection::onErrorOccurred);
    iObject::connect(m_protocol, &iINCProtocol::errorOccurred, this, &iINCConnection::onErrorOccurred);
    iObject::connect(m_protocol, &iINCProtocol::messageReceived, this, &iINCConnection::onMessageReceived);
}

iINCConnection::~iINCConnection()
{
    iObject::disconnect(m_protocol, IX_NULLPTR, this, IX_NULLPTR);
    iObject::disconnect(m_protocol->device(), IX_NULLPTR, this, IX_NULLPTR);

    delete m_protocol;
    clearHandshake();
}

iString iINCConnection::peerAddress(bool withScheme) const
{
    return m_protocol->device()->peerAddress(withScheme);
}

bool iINCConnection::isConnected() const
{
    return m_protocol->device()->isOpen();
}

xuint32 iINCConnection::nextSequence()
{
    return m_protocol->nextSequence();
}

bool iINCConnection::isLocal() const
{
    return m_protocol->device()->isLocal();
}

iSharedDataPointer<iMemPool> iINCConnection::mempool() const
{
    return m_protocol->mempool();
}

void iINCConnection::enableMempool(iSharedDataPointer<iMemPool> pool)
{
    m_protocol->enableMempool(pool);
}

void iINCConnection::sendEvent(const iStringView& eventName, xuint16 version, const iByteArray& data)
{
    iINCMessage msg(INC_MSG_EVENT, m_connId, m_protocol->nextSequence());
    msg.setFlags(INC_MSG_FLAG_NOACK);
    msg.payload().putUint16(version);
    msg.payload().putString(eventName.toString());
    msg.payload().putBytes(data);
    m_protocol->sendMessage(msg);
}

iSharedDataPointer<iINCOperation> iINCConnection::pingpong()
{
    // Create PING message and send it - protocol creates and tracks operation
    iINCMessage msg(INC_MSG_PING, m_connId, m_protocol->nextSequence());
    iSharedDataPointer<iINCOperation> op = m_protocol->sendMessage(msg);
    if (!op) return op;

    return op;
}

void iINCConnection::releaseOperation(iINCOperation* op)
{
    m_protocol->releaseOperation(op);
}

iSharedDataPointer<iINCOperation> iINCConnection::sendMessage(const iINCMessage& msg)
{
    return m_protocol->sendMessage(msg);
}

iSharedDataPointer<iINCOperation> iINCConnection::sendBinaryData(xuint32 channel, xint64 pos, const iByteArray& data)
{
    return m_protocol->sendBinaryData(channel, true, pos, data);
}

bool iINCConnection::isSubscribed(const iStringView& eventName) const
{
    for (std::vector<iString>::const_iterator it = m_subscriptions.begin(); it != m_subscriptions.end(); ++it) {
        if (matchesPattern(eventName, *it)) {
            return true;
        }
    }
    return false;
}

void iINCConnection::addSubscription(const iString& pattern)
{
    // Check if already subscribed
    for (std::vector<iString>::iterator it = m_subscriptions.begin(); it != m_subscriptions.end(); ++it) {
        if (*it == pattern) {
            return;
        }
    }

    m_subscriptions.push_back(pattern);
    ilog_debug("[", m_peerName, "] Subscribed to: ", pattern);
}

void iINCConnection::removeSubscription(const iString& pattern)
{
    std::vector<iString>::iterator it = std::find(m_subscriptions.begin(), m_subscriptions.end(), pattern);
    if (it != m_subscriptions.end()) {
        m_subscriptions.erase(it);
        ilog_debug("[", m_peerName, "] Unsubscribed from: ", pattern);
    }
}

void iINCConnection::close()
{
    if (m_protocol->device()->isOpen()) {
        m_protocol->cancelAllOperations(INC_ERROR_DISCONNECTED);
        m_protocol->device()->close();
        IEMIT disconnected(this);
    }
}

void iINCConnection::byebye(xint32 errorCode, bool graceful)
{
    if (!isConnected())
        return;

    // A BYEBYE is a request that the peer answers, a BYEBYE_ACK of sequence 0 a notice nothing answers
    iINCMessage farewell(graceful ? INC_MSG_BYEBYE : INC_MSG_BYEBYE_ACK, m_connId, graceful ? m_protocol->nextSequence() : 0);
    farewell.payload().putInt32(errorCode);
    iSharedDataPointer<iINCOperation> op = m_protocol->sendMessage(farewell);
    // A notice, a BYEBYE said before or one that could not go out leaves no answer to wait for; a
    // write that failed closed the connection on the spot
    if (!op || (iINCOperation::STATE_RUNNING != op->getState()) || !isConnected()) {
        close();
        return;
    }

    // Nothing goes out behind it and nothing comes in but the answer, which ends the connection like
    // the timeout does
    m_protocol->closeWrite();
    op->setTimeout(BYEBYE_ANSWER_TIMEOUT_MS);
    op->setFinishedCallback(&iINCConnection::onByebyeFinished, this);
}

void iINCConnection::onByebyeFinished(iINCOperation* operation, void* userData)
{
    // Closing the connection fails the operation and deleting it cancels it, which leaves nothing to do
    const iINCOperation::State state = operation->getState();
    if ((iINCOperation::STATE_DONE == state) || (iINCOperation::STATE_TIMEOUT == state))
        static_cast<iINCConnection*>(userData)->close();
}

void iINCConnection::setHandshakeHandler(iINCHandshake* handshake)
{
    m_handshake = handshake;
}

void iINCConnection::clearHandshake()
{
    if (IX_NULLPTR == m_handshake) return;

    delete m_handshake;
    m_handshake = IX_NULLPTR;
}

bool iINCConnection::matchesPattern(iStringView eventName, const iString& pattern) const
{
    // Simple wildcard matching: "system.*" matches "system.shutdown"
    if (pattern.endsWith(".*")) {
        iStringView prefix(pattern.constData(), pattern.length() - 2);
        return eventName.startsWith(prefix);
    }

    // Exact match
    return eventName == iStringView(pattern);
}

xuint32 iINCConnection::registerChannel(iINCChannel* channel)
{
    if (!channel->channelId()) {
        ilog_warn("[", m_peerName, "][", channel->channelId(), "] Invalid channel ID");
        return 0;
    }

    m_channels[channel->channelId()] = channel;
    ilog_debug("[", m_peerName, "][", channel->channelId(), "] Allocated channel, mode=", channel->mode());
    return channel->channelId();
}

iINCChannel* iINCConnection::unregisterChannel(xuint32 channelId)
{
    ChannelMap::iterator it = m_channels.find(channelId);
    if (it == m_channels.end()) {
        // A peer may close a channel twice, or one it never had
        ilog_debug("[", m_peerName, "][", channelId, "] Channel not found for connection");
        return IX_NULLPTR;
    }

    ilog_debug("[", m_peerName, "][", channelId, "] Released channel");
    iINCChannel* channel = it->second;
    m_channels.erase(it);
    return channel;
}

iINCChannel::Mode iINCConnection::channelMode(xuint32 channelId) const
{
    ChannelMap::const_iterator it = m_channels.find(channelId);
    return (it != m_channels.end()) ? it->second->mode() : iINCChannel::MODE_NONE;
}

bool iINCConnection::isReadableChannel(void* connection, xuint32 channelId)
{
    return 0 != (static_cast<const iINCConnection*>(connection)->channelMode(channelId) & iINCChannel::MODE_READ);
}

void iINCConnection::filterOutgoingFrames(bool enable)
{
    m_protocol->setChannelFilter(enable ? &iINCConnection::isReadableChannel : IX_NULLPTR, enable ? this : IX_NULLPTR);
}

iINCConnection::CallAdmission iINCConnection::admitCall(xuint32 seqNum, int limit, xint64 timeout)
{
    if (limit <= 0)
        return CALL_ADMITTED;

    // A call nobody answered in time stops counting, so a server that drops calls locks no client out for good
    PendingCalls::Queue& queue = m_pendingCalls.queue;
    PendingCalls::Index& index = m_pendingCalls.index;
    const xint64 now = iDeadlineTimer::current(CoarseTimer).deadlineNSecs();
    while (!queue.empty() && (queue.front().expiry <= now)) {
        index.erase(queue.front().sequence);
        queue.pop_front();
    }

    // Clients never reuse the sequence of a call still waiting, but a datagram may arrive twice
    if (index.find(seqNum) != index.end())
        return CALL_REPEATED;

    if (static_cast<int>(index.size()) >= limit)
        return CALL_REFUSED;

    PendingCalls::Call call;
    call.expiry = (timeout > 0) ? (now + timeout) : std::numeric_limits<xint64>::max();
    call.sequence = seqNum;
    index[seqNum] = queue.insert(queue.end(), call);
    return CALL_ADMITTED;
}

void iINCConnection::deliverReply(iINCMessage reply)
{
    PendingCalls::Index::iterator it = m_pendingCalls.index.find(reply.sequenceNumber());
    if (it != m_pendingCalls.index.end()) {
        m_pendingCalls.queue.erase(it->second);
        m_pendingCalls.index.erase(it);
    }

    m_protocol->sendMessage(reply);
}

void iINCConnection::clearChannels()
{
    // A channel's destructor never finds itself or its siblings in a table being walked
    ChannelMap channels;
    channels.swap(m_channels);
    for (ChannelMap::iterator it = channels.begin(); it != channels.end(); ++it)
        delete it->second;
}

void iINCConnection::onBinaryDataReceived(xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data)
{
    ChannelMap::const_iterator it = m_channels.find(channelId);
    if (it == m_channels.end()) {
        m_protocol->metrics().onBinaryFrameUnknownChannel();
        ilog_notice("[", m_peerName, "][", channelId, "] invalid channel for binary data received");
        if (broadcast) return;

        iINCMessage reply(INC_MSG_BINARY_DATA_ACK, channelId, seqNum);
        reply.payload().putInt32(-1);
        m_protocol->sendMessage(reply);
        return;
    }

    it->second->onBinaryDataReceived(this, channelId, seqNum, broadcast, pos, data);
}

bool iINCConnection::isChannelAllocated(xuint32 channelId) const
{
    return m_channels.find(channelId) != m_channels.end();
}

void iINCConnection::onErrorOccurred(xint32 errorCode)
{
    IEMIT errorOccurred(this, errorCode);
}

void iINCConnection::onMessageReceived(const iINCMessage& msg)
{
    IEMIT messageReceived(this, msg);
}

void iINCConnection::disconnected(iINCConnection* conn) ISIGNAL(disconnected, conn)

void iINCConnection::messageReceived(iINCConnection* conn, iINCMessage msg) ISIGNAL(messageReceived, conn, msg)

void iINCConnection::errorOccurred(iINCConnection* conn, xint32 errorCode) ISIGNAL(errorOccurred, conn, errorCode)

} // namespace iShell
