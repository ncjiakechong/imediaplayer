/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iinccontext.cpp
/// @brief   context of INC(Inter Node Communication)
/// @details Client-side connection context with auto-reconnect support
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include <algorithm>
#include <core/inc/iinccontext.h>
#include <core/inc/iincoperation.h>
#include <core/inc/iincmessage.h>
#include <core/inc/iincerror.h>
#include <core/kernel/ievent.h>
#include <core/kernel/itimer.h>
#include <core/kernel/ieventsource.h>
#include <core/kernel/ieventdispatcher.h>
#include <core/io/ilog.h>
#include <core/io/iurl.h>
#include <core/io/iiodevice.h>

#include "inc/iincengine.h"
#include "inc/iincdevice.h"
#include "inc/iincprotocol.h"
#include "inc/iinchandshake.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

/// An attempt always ends: without a configured connect timeout it gets this one
static const int FALLBACK_CONNECT_TIMEOUT_MS = 3000;

static int connectTimeoutOf(const iINCContextConfig& config)
{
    return (config.connectTimeoutMs() > 0) ? config.connectTimeoutMs() : FALLBACK_CONNECT_TIMEOUT_MS;
}

/// A refusal of this client's version, capabilities, credentials or route, which a retry cannot change
static bool isFinalRefusal(xint32 errorCode)
{
    switch (errorCode) {
    case INC_ERROR_PROTOCOL_MISMATCH:
    case INC_ERROR_HANDSHAKE_FAILED:
    case INC_ERROR_AUTH_FAILED:
    case INC_ERROR_ACCESS_DENIED:
    case INC_ERROR_SERVER_NOT_FOUND:
    case INC_ERROR_HOP_LIMIT_EXCEEDED:
        return true;
    default:
        return false;
    }
}

/// A transport that failed, over which nothing reaches the server any more
static bool isTransportFailure(xint32 errorCode)
{
    switch (errorCode) {
    case INC_ERROR_CONNECTION_FAILED:
    case INC_ERROR_DISCONNECTED:
    case INC_ERROR_WRITE_FAILED:
        return true;
    default:
        return false;
    }
}

iINCContext::iINCContext(const iStringView& name, iObject *parent)
    : iObject(iString(name), parent)
    , m_engine(IX_NULLPTR)
    , m_connection(IX_NULLPTR)
    , m_ioThread(IX_NULLPTR)
    , m_state(STATE_READY)
    , m_customState(STATE_READY)
    , m_connectMode(0)
    , m_reconnectTimerId(0)
    , m_reconnectAttempts(0)
    , m_connectTimerId(0)
    , m_jitterState(static_cast<xuint32>(iDeadlineTimer::current(PreciseTimer).deadlineNSecs())
                    ^ static_cast<xuint32>(reinterpret_cast<xuintptr>(this)))
    , m_refused(false)
    , m_directRefused(false)
{
    if (0 == m_jitterState) m_jitterState = 0x9E3779B9u;

    // Create engine - each context owns its own engine
    m_engine = new iINCEngine(this);
    m_engine->initialize();
}

iINCContext::~iINCContext()
{
    doClose(STATE_TERMINATED, true);

    if (m_engine) {
        m_engine->shutdown();
        delete m_engine;
        m_engine = IX_NULLPTR;
    }
}

iINCContext::State iINCContext::state() const
{
    if ((STATE_FAILED != m_state) && (STATE_TERMINATED != m_state)) {
        return m_state;
    }

    if (m_refused) {
        return m_state;
    }

    if (!m_routerUrl.isEmpty() && (0x01 == m_connectMode)) {
        return STATE_CONNECTING;
    }

    if (m_config.autoReconnect() && m_reconnectAttempts < m_config.maxReconnectAttempts()) {
        return STATE_CONNECTING;
    }

    return m_state;
}

void iINCContext::setState(State newState)
{
    m_state = newState;
    if (STATE_CONNECTED == m_state) {
        m_reconnectAttempts = 0;
        if (m_connectTimerId) {
            killTimer(m_connectTimerId);
            m_connectTimerId = 0;
        }
    }

    State current = state();
    if (current == m_customState) return;

    State previous = m_customState;
    m_customState = current;
    if (previous != current) { IEMIT stateChanged(previous, current); }
}

int iINCContext::connectTo(const iStringView& serverUrl, const iStringView& routerUrl)
{
    if (STATE_CONNECTING == m_state || STATE_CONNECTED == m_state || STATE_AUTHORIZING == m_state) {
        ilog_warn("[", objectName(), "] Already connecting or connected");
        return INC_ERROR_ALREADY_CONNECTED;
    }

    iString server = serverUrl.isEmpty() ? m_config.defaultServer() : serverUrl.toString();
    if (server.isEmpty()) {
        ilog_error("[", objectName(), "] No server URL specified and no default server in config");
        return INC_ERROR_INVALID_ARGS;
    }

    m_serverUrl = server;
    m_routerUrl = routerUrl.toString();
    m_refused = false;
    m_directRefused = false;

    // Always start with direct
    m_connectMode = 0x01;
    return doConnect(m_serverUrl);
}

int iINCContext::doConnect(const iStringView& url)
{
    if (STATE_CONNECTING == m_state || STATE_CONNECTED == m_state || STATE_AUTHORIZING == m_state) {
        ilog_warn("[", objectName(), "] Already connecting or connected");
        return INC_ERROR_ALREADY_CONNECTED;
    }

    // This attempt replaces a retry scheduled before it
    if (m_reconnectTimerId != 0) {
        killTimer(m_reconnectTimerId);
        m_reconnectTimerId = 0;
    }
    
    setState(STATE_CONNECTING);

    // Create transport device using engine (EventSource is created but NOT attached yet)
    iINCDevice* device = m_engine->createClientTransport(url);
    if (!device) {
        ilog_error("[", objectName(), "] Failed to create transport device for", url);
        setState(STATE_FAILED);
        scheduleReconnect();
        return INC_ERROR_CONNECTION_FAILED;
    }

    // The attempt ends when it is not connected in time, whatever stage it is stuck in
    if (m_connectTimerId) killTimer(m_connectTimerId);
    m_connectTimerId = startTimer(connectTimeoutOf(m_config), 0, CoarseTimer);

    // Create protocol handler without parent (will be managed manually)
    // This allows moveToThread() if needed
    m_connection = new iINCConnection(device, 0);

    // Connect protocol/device signals FIRST
    iObject::connect(m_connection, &iINCConnection::errorOccurred, this, &iINCContext::onErrorOccurred);
    iObject::connect(m_connection, &iINCConnection::messageReceived, this, &iINCContext::onMessageReceived, iShell::DirectConnection);
    iObject::connect(m_connection->m_protocol, &iINCProtocol::binaryDataReceived, this, &iINCContext::onBinaryDataReceived);

    // Start IO thread if enabled in config
    if (m_config.enableIOThread()) {
        m_ioThread = new iThread();
        m_ioThread->setObjectName(objectName());

        m_ioThread->start();
        m_connection->moveToThread(m_ioThread);
        invokeMethod(device, &iINCDevice::startEventMonitoring, static_cast<iEventDispatcher*>(IX_NULLPTR));
    } else {
        // Run in main thread (single-threaded mode)
        device->startEventMonitoring(iEventDispatcher::instance());
    }

    // Start handshake
    iINCHandshake* handshake = new iINCHandshake(iINCHandshake::ROLE_CLIENT);
    handshake->setContextConfig(&m_config);

    iINCHandshakeData localData = handshake->localData();
    localData.nodeName = objectName();
    localData.targetServer = (m_connectMode & 0x0A) ? m_serverUrl : iString();  // 0x02|0x08 = router modes
    localData.hopCount = 0;
    handshake->setLocalData(localData);
    m_connection->setHandshakeHandler(handshake);

    iByteArray handshakeData = handshake->start();

    // Send handshake message - handshake uses custom binary protocol
    iINCMessage handshakeMsg(INC_MSG_HANDSHAKE, m_connection->connectionId(), m_connection->nextSequence());
    handshakeMsg.payload().setData(handshakeData);
    iSharedDataPointer<iINCOperation> op = m_connection->sendMessage(handshakeMsg);
    IX_ASSERT(op);
    op->ref();
    m_pendingOps.push_back(op.data());
    op->setTimeout(m_config.protocolTimeoutMs());
    op->setFinishedCallback(&iINCContext::onHandshakeTimeout, this);

    return INC_OK;
}

void iINCContext::close()
{
    doClose(STATE_TERMINATED, true);
}

void iINCContext::doClose(State state, bool sayByebye, xint32 errorCode)
{
    IX_ASSERT(STATE_TERMINATED == state || STATE_FAILED == state);

    // A retry still pending from an earlier failure must not revive a context closed meanwhile
    if (m_reconnectTimerId != 0) {
        killTimer(m_reconnectTimerId);
        m_reconnectTimerId = 0;
    }

    if (m_connectTimerId != 0) {
        killTimer(m_connectTimerId);
        m_connectTimerId = 0;
    }

    if (STATE_READY == m_state || STATE_TERMINATED == m_state || STATE_FAILED == m_state) {
        return;
    }

    // Stop IO thread if it was started
    if (IX_NULLPTR != m_ioThread) {
        ilog_debug("[", objectName(), "] Stopping IO thread...");
        m_ioThread->exit();
        m_ioThread->wait();
        delete m_ioThread;
        m_ioThread = IX_NULLPTR;
    }

    while (!m_pendingOps.empty()) {
        iINCOperation* op = m_pendingOps.back();
        m_pendingOps.pop_back();
        op->setFinishedCallback(IX_NULLPTR);
        op->cancel();
        op->deref();
    }

    // Cleanup protocol - delete directly instead of deleteLater
    // since IO thread has exited and can't process deleteLater events
    if (m_connection) {
        iObject::disconnect(m_connection, IX_NULLPTR, this, IX_NULLPTR);
        m_connection->moveToThread(iThread::currentThread());
        if (sayByebye) m_connection->sendByebye(errorCode);
        m_connection->close();
        m_connection->deleteLater();
        m_connection = IX_NULLPTR;
    }

    setState(state);
    IEMIT disconnected();
}

iSharedDataPointer<iINCOperation> iINCContext::callMethod(iStringView method, xuint16 version, const iByteArray& args, xint64 timeout)
{
    if (STATE_CONNECTED != m_state || !m_connection) {
        ilog_warn("[", objectName(), "] Context not ready, cannot call method");
        return iSharedDataPointer<iINCOperation>();
    }

    // Create and send method call message
    iINCMessage msg(INC_MSG_METHOD_CALL, m_connection->connectionId(), m_connection->nextSequence());
    msg.payload().putUint16(version);
    msg.payload().putString(method);
    msg.payload().putBytes(args);
    // Protocol creates and tracks the operation
    iSharedDataPointer<iINCOperation> op = m_connection->sendMessage(msg);
    if (!op) return op;

    op->setTimeout(timeout);
    return op;
}

iSharedDataPointer<iINCOperation> iINCContext::subscribe(iStringView pattern)
{
    if (STATE_CONNECTED != m_state || !m_connection) {
        ilog_warn("[", objectName(), "] Context not ready, cannot subscribe");
        return iSharedDataPointer<iINCOperation>();
    }

    // Create subscribe message and send it - protocol handles operation tracking
    iINCMessage msg(INC_MSG_SUBSCRIBE, m_connection->connectionId(), m_connection->nextSequence());
    msg.payload().putString(pattern);
    return m_connection->sendMessage(msg);
}

iSharedDataPointer<iINCOperation> iINCContext::unsubscribe(iStringView pattern)
{
    if (STATE_CONNECTED != m_state || !m_connection) {
        ilog_warn("[", objectName(), "] Context not ready, cannot unsubscribe");
        return iSharedDataPointer<iINCOperation>();
    }

    // Create unsubscribe message and send it - protocol handles operation tracking
    iINCMessage msg(INC_MSG_UNSUBSCRIBE, m_connection->connectionId(), m_connection->nextSequence());
    msg.payload().putString(pattern);
    return m_connection->sendMessage(msg);
}

iSharedDataPointer<iINCOperation> iINCContext::pingpong()
{
    if (STATE_CONNECTED != m_state || !m_connection ) {
        ilog_warn("[", objectName(), "] Context not ready, cannot ping");
        return iSharedDataPointer<iINCOperation>();
    }

    // Create PING message and send it - protocol handles operation tracking
    iSharedDataPointer<iINCOperation> op = m_connection->pingpong();
    if (!op) return op;

    op->setTimeout(m_config.protocolTimeoutMs());
    return op;
}

void iINCContext::onMessageReceived(iINCConnection* conn, const iINCMessage& msg)
{
    if ((msg.type() & 0x1) && (msg.type() != INC_MSG_HANDSHAKE_ACK) && (msg.type() != INC_MSG_STREAM_OPEN_ACK)) return;

    switch (msg.type()) {
    case INC_MSG_HANDSHAKE_ACK:
        handleHandshakeAck(conn, msg);
        break;

    case INC_MSG_STREAM_OPEN_ACK:
        handleStreamOpenAck(conn, msg);
        break;

    case INC_MSG_EVENT:
        handleEvent(conn, msg);
        break;

    case INC_MSG_PING: {
        // Respond with PONG to server's PING
        iINCMessage pong(INC_MSG_PONG, msg.channelID(), msg.sequenceNumber());
        conn->sendMessage(pong);
        break;
    }

    case INC_MSG_BYEBYE: {
        xint32 errorCode = INC_ERROR_DISCONNECTED;
        if (!msg.payload().getInt32(errorCode)) {
            ilog_notice("[", objectName(), "][", msg.channelID(), "][", msg.sequenceNumber(), "] Malformed BYEBYE");
            break;
        }
        ilog_warn("[", objectName(), "] Server says BYEBYE: ", iINCErrorString(errorCode), " (error ", errorCode, ")");
        // Closing and rescheduling belong to the context thread
        invokeMethod(this, &iINCContext::handleByebye, conn, errorCode);
        break;
    }

    default:
        ilog_notice("[", objectName(), "][", msg.channelID(), "][", msg.sequenceNumber(),
                    "] Unexpected message type:", msg.type());
        break;
    }
}

void iINCContext::onErrorOccurred(iINCConnection* conn, xint32 errorCode)
{
    if (conn != m_connection)
        return;

    ilog_warn("[", objectName(), "] error:", errorCode);

    if (isFinalRefusal(errorCode))
        noteFinalRefusal(errorCode);
    // Anything but a failed transport is this client refusing what the server sent, which the server is told
    if (isTransportFailure(errorCode))
        doClose(STATE_FAILED);
    else
        doClose(STATE_FAILED, true, errorCode);
    scheduleReconnect();
}

void iINCContext::onHandshakeTimeout(iINCOperation* operation, void* userData)
{
    iINCContext* self = static_cast<iINCContext*>(userData);
    iObject::invokeMethod(self, &iINCContext::handshakeOperationFinished, iSharedDataPointer<iINCOperation>(operation));
}

void iINCContext::handshakeOperationFinished(iSharedDataPointer<iINCOperation> completed)
{
    iINCContext* self = this;
    iINCOperation* operation = completed.data();
    // Remove from pending operations list and release reference
    std::list<iINCOperation*>::iterator it = std::find(self->m_pendingOps.begin(), self->m_pendingOps.end(), operation);
    if (it == self->m_pendingOps.end())
        return;

    self->m_pendingOps.erase(it);
    operation->deref();

    if (iINCOperation::STATE_TIMEOUT != operation->getState()) return;

    if (!self->m_connection || !self->m_connection->m_handshake
        || (iINCHandshake::STATE_COMPLETED == self->m_connection->m_handshake->state())) {
        return;
    }

    // Only a lost datagram needs another handshake; a stream would deliver a duplicate.
    // Either way the connect timeout ends an attempt that gets no answer.
    if (!self->m_connection->m_protocol->device()->isDatagram())
        return;

    iByteArray handshakeData = self->m_connection->m_handshake->start();
    IX_ASSERT(!handshakeData.isEmpty());

    // Send handshake message - handshake uses custom binary protocol
    iINCMessage handshakeMsg(INC_MSG_HANDSHAKE, self->m_connection->connectionId(), self->m_connection->nextSequence());
    handshakeMsg.payload().setData(handshakeData);
    iSharedDataPointer<iINCOperation> retryOp = self->m_connection->sendMessage(handshakeMsg);
    IX_ASSERT(retryOp);
    retryOp->ref();
    self->m_pendingOps.push_back(retryOp.data());
    retryOp->setTimeout(self->m_config.protocolTimeoutMs());
    retryOp->setFinishedCallback(&iINCContext::onHandshakeTimeout, self);
}

void iINCContext::handleHandshakeAck(iINCConnection* conn, const iINCMessage& msg)
{
    iINCHandshake* handshake = conn->m_handshake;
    if (!handshake) {
        ilog_notice("[", objectName(), "][", msg.channelID(), "][", msg.sequenceNumber(),
                    "] Received handshake ACK but no handshake in progress");
        return;
    }

    if (handshake->state() == iINCHandshake::STATE_COMPLETED) {
        ilog_notice("[", objectName(), "][", msg.channelID(), "][", msg.sequenceNumber(),
                    "] Handshake already completed");
        return;
    }

    // Process server's handshake response
    // Note: Handshake uses custom binary protocol, access raw data
    handshake->processHandshake(msg.payload().data());
    if (handshake->state() == iINCHandshake::STATE_FAILED) {
        ilog_error("[", objectName(), "][", msg.channelID(), "][", msg.sequenceNumber(),
                        "] Handshake failed:", handshake->errorMessage());
        const xint32 errorCode = handshake->errorCode();
        conn->clearHandshake();
        // This runs on the IO thread; closing and rescheduling belong to the context thread
        invokeMethod(this, &iINCContext::onErrorOccurred, conn, errorCode);
        return;
    }

    // Handshake completed successfully
    // CRITICAL: Save handshake data BEFORE clearHandshake() deletes it
    const iINCHandshakeData& remote = handshake->remoteData();
    conn->setConnectionId(msg.channelID());
    conn->setPeerName(remote.nodeName);
    conn->setPeerProtocolVersion(remote.protocolVersion);
    ilog_info("[", objectName(), "][", msg.channelID(), "][", msg.sequenceNumber(),
                "] Handshake completed with", conn->peerName(), "protocol version", conn->peerProtocolVersion());

    invokeMethod(this, &iINCContext::handshakeCompleted, conn);
}

void iINCContext::handshakeCompleted(iINCConnection* conn)
{
    if (conn != m_connection)
        return;

    // The path that answered is the one reconnecting keeps using
    if (m_connectMode == 0x01) m_connectMode = 0x04;
    else if (m_connectMode == 0x02) m_connectMode = 0x08;
    setState(STATE_CONNECTED);
}

void iINCContext::handleStreamOpenAck(iINCConnection* conn, const iINCMessage& msg)
{
    // Runs on the connection's thread before it reads the next frame, which may already be SHM data.
    iINCTagStruct result;
    result.setData(msg.payload().data());
    xuint32 channelId = 0;
    bool negotiation = false;
    xuint16 type = 0;
    iByteArray shmName;
    xint32 shmSize = 0;
    if (conn->mempool() || !result.getUint32(channelId) || !result.getBool(negotiation) || !negotiation
        || !result.getUint16(type) || (0 == type) || !result.getBytes(shmName) || !result.getInt32(shmSize))
        return;

    // The pool also backs exports, so only a shared type this context offered is acceptable.
    if (((MEMTYPE_SHARED_MEMFD != type) && (MEMTYPE_SHARED_POSIX != type)) || !(type & m_config.sharedMemoryType())) {
        ilog_notice("[", objectName(), "][", channelId, "][", msg.sequenceNumber(), "] Ignore shared memory type ", type, " that was not offered");
        return;
    }

    // Peer bytes carry no guaranteed terminator; own a copy before using them as a C string.
    const iByteArray useName = shmName.isEmpty() ? m_config.sharedMemoryName() : iByteArray(shmName.constData(), shmName.size());
    // The pool backs this context's own exports: the server may shrink it but never grow it past the configured size.
    const xuint32 localSize = m_config.sharedMemorySize();
    const xuint32 useSize = ((shmSize > 0) && (static_cast<xuint32>(shmSize) < localSize)) ? static_cast<xuint32>(shmSize) : localSize;
    ilog_info("[", objectName(), "][", channelId, "][", msg.sequenceNumber(),
                "] Create mempool with type:", type, " name:", useName, " size:", useSize);
    iMemPool* memPool = iMemPool::create(objectName().toUtf8().constData(), useName.constData(), static_cast<MemType>(type), useSize, true, m_config.sharedMemoryBlockSize());
    conn->enableMempool(iSharedDataPointer<iMemPool>(memPool));
}

void iINCContext::handleEvent(iINCConnection*, const iINCMessage& msg)
{
    // Parse version, event name and data with type-safe API
    xuint16 version;
    iString eventName;
    iByteArray data;

    if (!msg.payload().getUint16(version)
        || !msg.payload().getString(eventName)
        || !msg.payload().getBytes(data)
        || !msg.payload().eof()) {
        ilog_notice("[", objectName(), "][", msg.channelID(), "][", msg.sequenceNumber(),
                    "] Failed to parse event payload");
        return;
    }

    IEMIT eventReceived(eventName, version, data);
}

void iINCContext::handleByebye(iINCConnection* conn, xint32 errorCode)
{
    if (conn != m_connection)
        return;

    if (isFinalRefusal(errorCode))
        noteFinalRefusal(errorCode);
    doClose(STATE_FAILED);
    scheduleReconnect();
}

void iINCContext::noteFinalRefusal(xint32 errorCode)
{
    // connectTo() promises the router once the direct path fails; the router may answer differently
    if (!m_routerUrl.isEmpty() && (0x01 == m_connectMode)) {
        ilog_warn("[", objectName(), "] Server refused this client (error ", errorCode, "), trying the router");
        m_directRefused = true;
        return;
    }

    ilog_error("[", objectName(), "] Server refused this client (error ", errorCode, "), not reconnecting");
    m_refused = true;
}

xint64 iINCContext::nextReconnectDelay()
{
    const xint64 base = (m_config.reconnectIntervalMs() > 0) ? m_config.reconnectIntervalMs() : 1;
    const xint64 cap = (m_config.maxReconnectIntervalMs() > base) ? m_config.maxReconnectIntervalMs() : base;
    xint64 ceiling = base;
    for (int attempt = 0; (attempt < m_reconnectAttempts) && (ceiling < cap); ++attempt)
        ceiling *= 2;
    if (ceiling > cap) ceiling = cap;

    // Full jitter: clients that lost the same server spread over the whole window instead of retrying together
    m_jitterState ^= m_jitterState << 13;
    m_jitterState ^= m_jitterState >> 17;
    m_jitterState ^= m_jitterState << 5;
    return static_cast<xint64>(m_jitterState % static_cast<xuint64>(ceiling + 1));
}

void iINCContext::scheduleReconnect()
{
    if (STATE_FAILED != m_state)
        return;

    // Cancel existing timer if any
    if (m_reconnectTimerId != 0) {
        killTimer(m_reconnectTimerId);
        m_reconnectTimerId = 0;
    }

    if (m_refused) {
        return;
    }

    do {
        // force to try router url
        if (!m_routerUrl.isEmpty() && (0x01 == m_connectMode)) {
            break;
        }

        if (!m_config.autoReconnect() || m_serverUrl.isEmpty()) {
            return;
        }

        if (m_reconnectAttempts >= m_config.maxReconnectAttempts()) {
            ilog_warn("[", objectName(), "] Reconnect attempts exceed limit ", m_reconnectAttempts);
            return;
        }
    } while (false);

    const xint64 delay = nextReconnectDelay();
    ilog_debug("[", objectName(), "] Next connection attempt in ", delay, " ms");
    m_reconnectTimerId = startTimer(static_cast<int>(delay), 0, CoarseTimer);
}

bool iINCContext::event(iEvent* e)
{
    do {
        if (e->type() != iEvent::Timer) break;

        iTimerEvent* te = static_cast<iTimerEvent*>(e);
        if (te->timerId() == m_connectTimerId) {
            killTimer(m_connectTimerId);
            m_connectTimerId = 0;
            if (STATE_CONNECTED == m_state) return true;

            ilog_warn("[", objectName(), "] Not connected within ", connectTimeoutOf(m_config), " ms, giving up this attempt");
            doClose(STATE_FAILED, true, INC_ERROR_TIMEOUT);
            scheduleReconnect();
            return true;
        }

        if (te->timerId() != m_reconnectTimerId) break;

        killTimer(m_reconnectTimerId);
        m_reconnectTimerId = 0;
        ++m_reconnectAttempts;

        // switch to next url; a direct path that refused for good is not tried again
        if (!(m_connectMode & 0x0C) && !m_routerUrl.isEmpty() && !((0x02 == m_connectMode) && m_directRefused)) {
            m_connectMode ^= 0x03;  // toggle: 0x01 <-> 0x02
        }
        iString url = (m_connectMode & 0x0A) ? m_routerUrl : m_serverUrl;  // 0x02|0x08 = router
        ilog_info("[", objectName(), "] Attempting reconnection to ", url, " ", m_reconnectAttempts, " times");
        if (doConnect(url) != INC_OK) {
            scheduleReconnect();
        }

        return true;
    } while (false);

    return iObject::event(e);
}

iSharedDataPointer<iINCOperation> iINCContext::requestChannel(const iString& name, xuint32 mode)
{
    if (STATE_CONNECTED != m_state || !m_connection) {
        ilog_error("[", objectName(), "] Context not ready for channel request");
        return iSharedDataPointer<iINCOperation>();
    }

    // Prepare STREAM_OPEN message with mode in payload using type-safe API
    iINCMessage msg(INC_MSG_STREAM_OPEN, m_connection->connectionId(), m_connection->nextSequence());  // Protocol assigns sequence number
    msg.payload().putString(name);
    msg.payload().putUint32(mode);
    msg.payload().putBool(!m_config.disableSharedMemory() || m_connection->mempool());

    if (m_connection->mempool()) {
        // send current config to server
        msg.payload().putUint16(m_connection->mempool()->type());
        msg.payload().putBytes(m_config.sharedMemoryName());
    } else if (!m_config.disableSharedMemory()) {
        // If this is the first stream and shared memory is not negotiated yet,
        // include shared memory negotiation parameters
        msg.payload().putUint16(m_config.sharedMemoryType());
        msg.payload().putBytes(m_config.sharedMemoryName());
    } else {}

    // Send request - protocol creates and tracks operation
    iSharedDataPointer<iINCOperation> op = m_connection->sendMessage(msg);
    if (!op) return op;

    ilog_info("[", objectName(), "][0][", op->sequenceNumber(),
                "] Sent async channel request, mode=", mode);
    op->setTimeout(m_config.protocolTimeoutMs());
    return op;
}

iSharedDataPointer<iINCOperation> iINCContext::releaseChannel(xuint32 channelId)
{
    if (STATE_CONNECTED != m_state || !m_connection) {
        ilog_error("[", objectName(), "][", channelId,
                    "] Context not ready for channel release");
        return iSharedDataPointer<iINCOperation>();
    }

    // Send release request to server with type-safe API
    iINCMessage msg(INC_MSG_STREAM_CLOSE, channelId, m_connection->nextSequence());
    iSharedDataPointer<iINCOperation> op = m_connection->sendMessage(msg);
    if (!op) return op;

    ilog_info("[", objectName(), "][", channelId, "][", op->sequenceNumber(),
                "] Sent async channel release request");
    op->setTimeout(m_config.protocolTimeoutMs());
    return op;
}

xuint32 iINCContext::registerChannel(iINCChannel* channel)
{
    if (STATE_CONNECTED != m_state || !m_connection) {
        ilog_warn("[", objectName(), "] Context not connected, channel not registered");
        return 0;
    }
    return m_connection->registerChannel(channel);
}

iINCChannel* iINCContext::unregisterChannel(xuint32 channelId)
{
    if (!m_connection) return IX_NULLPTR;
    return m_connection->unregisterChannel(channelId);
}

void iINCContext::onBinaryDataReceived(xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data)
{
    // Queued data from a closed connection must not be routed or acked on its successor.
    if (!m_connection || sender() != m_connection->m_protocol) return;
    m_connection->onBinaryDataReceived(channelId, seqNum, broadcast, pos, data);
}

void iINCContext::onStreamOperationFinished(iINCOperation* operation, void* userData)
{
    iINCContext* self = static_cast<iINCContext*>(userData);
    iObject::invokeMethod(self, &iINCContext::streamOperationFinished, iSharedDataPointer<iINCOperation>(operation));
}

void iINCContext::streamOperationFinished(iSharedDataPointer<iINCOperation> operation)
{
    IEMIT streamOperationDone(operation);
}

iSharedDataPointer<iINCOperation> iINCContext::sendBinaryData(xuint32 channel, xint64 pos, const iByteArray& data)
{
    if (STATE_CONNECTED != m_state || !m_connection) {
        ilog_warn("[", objectName(), "][", channel, "] Context not connected, binary data not sent");
        return iSharedDataPointer<iINCOperation>();
    }
    return m_connection->sendBinaryData(channel, pos, data);
}

iByteArray iINCContext::acquireBuffer(xsizetype size)
{
    if (STATE_CONNECTED != m_state || !m_connection) return iByteArray();
    return iINCProtocol::acquireBuffer(m_connection->mempool().data(), size);
}

void iINCContext::ackDataReceived(xuint32 channel, xuint32 seqNum, xint32 size)
{
    // Data delivered before a disconnect may still be acknowledged after it.
    if (STATE_CONNECTED != m_state || !m_connection) {
        ilog_debug("[", objectName(), "][", channel, "][", seqNum, "] Context not connected, ack dropped");
        return;
    }
    iINCMessage msg(INC_MSG_BINARY_DATA_ACK, channel, seqNum);
    msg.payload().putInt32(size);
    m_connection->sendMessage(msg);
}

void iINCContext::stateChanged(State previous, State current) ISIGNAL(stateChanged, previous, current)

void iINCContext::disconnected() ISIGNAL(disconnected)

void iINCContext::eventReceived(iString eventName, xuint16 version, iByteArray data) ISIGNAL(eventReceived, eventName, version, data)

void iINCContext::streamOperationDone(iSharedDataPointer<iINCOperation> operation) ISIGNAL(streamOperationDone, operation)

} // namespace iShell
