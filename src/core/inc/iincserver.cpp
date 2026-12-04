/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincserver.cpp
/// @brief   Server implementation
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#include <algorithm>

#include <core/inc/iincserver.h>
#include <core/inc/iincconnection.h>
#include <core/inc/iincmessage.h>
#include <core/inc/iincerror.h>
#include <core/kernel/ieventsource.h>
#include <core/kernel/ieventdispatcher.h>
#include <core/utils/ivarlengtharray.h>
#include <core/utils/ialgorithms.h>
#include <core/io/ilog.h>
#include <core/io/iurl.h>

#include "inc/iincengine.h"
#include "inc/iincprotocol.h"
#include "inc/iincmetrics.h"
#include "inc/iinchandshake.h"
#include "inc/iincadmission.h"
#include "inc/itcpdevice.h"
#include "inc/iunixdevice.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

// MEMFD is preferred over POSIX; a type this build or system cannot create falls back to the next.
static iMemPool* createSharedPool(const char* name, const char* prefix, xuint16 types, size_t size, bool perClient, size_t blockSize)
{
    const MemType preference[] = { MEMTYPE_SHARED_MEMFD, MEMTYPE_SHARED_POSIX };
    for (size_t i = 0; i < sizeof(preference) / sizeof(preference[0]); ++i) {
        if (!(types & preference[i])) continue;

        iMemPool* pool = iMemPool::create(name, prefix, preference[i], size, perClient, blockSize);
        if (IX_NULLPTR != pool) return pool;
    }

    return IX_NULLPTR;
}

iINCServer::iINCServer(const iStringView& name, iObject *parent)
    : iObject(iString(name), parent)
    , m_listening(false)
    , m_listenSession(0)
    , m_engine(IX_NULLPTR)
    , m_ioThread(IX_NULLPTR)
    , m_supervisor(IX_NULLPTR)
    , m_nextChannelId(0)
{
    // Create and initialize engine
    m_engine = new iINCEngine(this);
    if (!m_engine->initialize()) {
        ilog_error("[", objectName(), "] Failed to initialize engine");
    }
}

iINCServer::~iINCServer()
{
    close();

    if (m_engine) {
        m_engine->shutdown();
        delete m_engine;
        m_engine = IX_NULLPTR;
    }
}

void iINCServer::setConfig(const iINCServerConfig& config)
{
    if (m_listening) {
        ilog_warn("[", objectName(), "] Configuration ignored while listening; close() first");
        return;
    }

    m_config = config;
}

int iINCServer::listenOn(const iStringView& url)
{
    if (m_listening) {
        ilog_warn("[", objectName(), "] Already listening");
        return INC_ERROR_INVALID_STATE;
    }

    if (url.isEmpty()) {
        ilog_error("[", objectName(), "] No listen URL specified and no listen address in config");
        return INC_ERROR_INVALID_ARGS;
    }

    // The global pool lives for one listening session; close() releases it.
    if (!m_config.disableSharedMemory()) {
        m_globalPool = createSharedPool(objectName().toUtf8().constData(), m_config.sharedMemoryName().constData(), m_config.sharedMemoryType(),
                                        m_config.sharedMemorySize(), false, m_config.sharedMemoryBlockSize());
        if (m_globalPool) {
            ilog_info("[", objectName(), "] Created global memory pool with type:", m_globalPool->type(), " name:", m_config.sharedMemoryName().constData());
        } else {
            ilog_warn("[", objectName(), "] No global memory pool for types:", m_config.sharedMemoryType(), " name:", m_config.sharedMemoryName().constData());
        }
    }

    // Start IO thread before creating devices (so moveToThread works immediately)
    if (m_config.enableIOThread()) {
        m_ioThread = new iThread();
        m_ioThread->setObjectName("iINCServer.IOThread-" + objectName());
        m_ioThread->start(m_config.highPriority() ? iThread::HighestPriority : iThread::InheritPriority);
    }

    // Create listening devices for each URL and connect signals
    iString urlStr = url.toString();
    IX_ASSERT(m_listenDevices.empty());
    std::list<iString> urls = urlStr.split(iString(";"), iShell::SkipEmptyParts);
    for (std::list<iString>::const_iterator it = urls.begin(); it != urls.end(); ++it) {
        iString singleUrl = it->trimmed();
        if (singleUrl.isEmpty()) continue;

        iINCDevice* device = m_engine->createServerTransport(singleUrl);
        if (!device) continue;

        // A datagram peer that does not open with a handshake is dropped before it costs a connection
        device->setHandshakeRequired(true);
        m_listenDevices.push_back(device);
        iObject::connect(device, &iINCDevice::customer, this, &iINCServer::handleCustomer, iShell::DirectConnection);
        iObject::connect(device, &iINCDevice::newConnection, this, &iINCServer::handleNewConnection, iShell::DirectConnection);
        ilog_info("[", objectName(), "] Listening on ", singleUrl);
    }

    if(m_listenDevices.empty()) {
        ilog_error("[", objectName(), "] No valid listen URLs provided");
        close();
        return INC_ERROR_INVALID_ARGS;
    }

    // The supervisor knows every listener before the first accept, and shares the IO thread with the connections
    m_supervisor = new iINCSupervisor(objectName(), ++m_listenSession, iINCAdmission::limitsOf(m_config), m_listenDevices);
    iObject::connect(m_supervisor, &iINCSupervisor::handshakeExpired, this, &iINCServer::expireHandshake, iShell::DirectConnection);
    iObject::connect(m_supervisor, &iINCSupervisor::livenessCheckDue, this, &iINCServer::checkLiveness, iShell::DirectConnection);
    // close() belongs to the owner thread
    iObject::connect(m_supervisor, &iINCSupervisor::listenersLost, this, &iINCServer::handleListenersLost, iShell::QueuedConnection);
    if (m_ioThread && m_config.enableIOThread())
        m_supervisor->moveToThread(m_ioThread);

    // Start monitoring only now, so no connection arrives before its signals are connected
    for (size_t i = 0; i < m_listenDevices.size(); ++i) {
        iINCDevice* device = m_listenDevices[i];
        if (m_ioThread && m_config.enableIOThread()) {
            device->moveToThread(m_ioThread);
            invokeMethod(device, &iINCDevice::startEventMonitoring, static_cast<iEventDispatcher*>(IX_NULLPTR));
        } else {
            device->startEventMonitoring(iEventDispatcher::instance());
        }
    }

    m_listening = true;
    return INC_OK;
}

void iINCServer::close()
{
    if (!m_listening && !m_ioThread && !m_globalPool) {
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

    if (m_supervisor) {
        if (m_supervisor->thread() == iThread::currentThread()) {
            // Without an IO thread close() may be reached from inside one of its calls, so it only goes quiet now
            m_supervisor->shutdown();
            m_supervisor->deleteLater();
        } else {
            // Adopted from the finished IO thread, whose dispatcher kept the timer ids; the destructor returns them
            m_supervisor->moveToThread(iThread::currentThread());
            delete m_supervisor;
        }
        m_supervisor = IX_NULLPTR;
    }

    // Now delete all connections - IO thread has stopped
    while (!m_connections.empty()) {
        ConnectionMap::iterator it = m_connections.begin();
        iINCConnection* conn = it->second;
        m_connections.erase(it);

        onConnectionClosed(conn);
        iObject::disconnect(conn, IX_NULLPTR, this, IX_NULLPTR);
        conn->moveToThread(iThread::currentThread());
        // Nothing is left to wait for the client here; the kernel still delivers the BYEBYE after the close
        conn->sendByebye(INC_ERROR_DISCONNECTED);
        conn->close();
        conn->clearChannels();
        conn->deleteLater();
    }

    // Close listening devices
    for (size_t i = 0; i < m_listenDevices.size(); ++i) {
        iObject::disconnect(m_listenDevices[i], IX_NULLPTR, this, IX_NULLPTR);
        m_listenDevices[i]->moveToThread(iThread::currentThread());
        m_listenDevices[i]->close();
        m_listenDevices[i]->deleteLater();
    }
    m_listenDevices.clear();

    m_globalPool.reset();
    m_listening = false;
    ilog_info("[", objectName(), "] Server closed");
}

struct __Action
{
    enum Kind { BROADCAST, METRICS };
    Kind kind;
    iString eventName;
    xuint16 version;
    iByteArray data;
    bool perConnection;
    iString metrics;
};

void iINCServer::broadcastEvent(const iStringView& eventName, xuint16 version, const iByteArray& data)
{
    if (m_listenDevices.empty()) {
        return;
    }

    __Action* action = new __Action;
    action->kind = __Action::BROADCAST;
    action->eventName = eventName.toString();
    action->version = version;
    action->data = data;

    // Dispatch to IO thread via any listen device (all share the same IO thread).
    // handleCustomer runs via DirectConnection on the device's thread.
    IEMIT invokeMethod(m_listenDevices[0], &iINCDevice::customer, reinterpret_cast<xintptr>(action));
}

void iINCServer::handleCustomer(xintptr action)
{
    __Action* evt = reinterpret_cast<__Action*>(action);
    if (__Action::METRICS == evt->kind) {
        // The blocked caller owns the request.
        evt->metrics = collectMetrics(evt->perConnection);
        return;
    }

    // A failed send closes its connection, which erases it from m_connections.
    iVarLengthArray<xuint32, 16> subscribers;
    for (ConnectionMap::const_iterator it = m_connections.begin(); it != m_connections.end(); ++it) {
        if (!it->second->isClosing() && it->second->isSubscribed(evt->eventName))
            subscribers.append(it->first);
    }

    for (int i = 0; i < subscribers.size(); ++i) {
        ConnectionMap::iterator it = m_connections.find(subscribers[i]);
        if (it != m_connections.end())
            it->second->sendEvent(evt->eventName, evt->version, evt->data);
    }

    delete evt;
}

bool iINCServer::handleSubscribe(iINCConnection* conn, const iString& pattern)
{
    // Default: allow all subscriptions
    IX_UNUSED(conn);
    IX_UNUSED(pattern);
    return true;
}

void iINCServer::handleNewConnection(iINCDevice* incDevice)
{
    if (!incDevice) {
        return;
    }

    // Admission counts the connection as pending until its handshake completes
    xuint32 connId = ++m_nextChannelId;
    if (!m_supervisor || !m_supervisor->admit(connId, incDevice)) {
        incDevice->close();
        incDevice->deleteLater();
        return;
    }

    // Create connection object (it will create protocol internally)
    iINCConnection* conn = new iINCConnection(incDevice, connId);
    // sendBinaryData() is called from any thread, so channels are checked where the table lives
    conn->filterOutgoingFrames(true);

    // Create handshake handler for this connection
    iINCHandshake* handshake = new iINCHandshake(iINCHandshake::ROLE_SERVER);
    handshake->setServerConfig(&m_config);
    iINCHandshakeData localData = handshake->localData();
    localData.nodeName = objectName();
    handshake->setLocalData(localData);
    conn->setHandshakeHandler(handshake);

    // Connect all forwarding signals from connection
    iObject::connect(conn, &iINCConnection::disconnected, this, &iINCServer::onClientDisconnected, iShell::DirectConnection);
    iObject::connect(conn, &iINCConnection::errorOccurred, this, &iINCServer::onConnectionErrorOccurred, iShell::DirectConnection);
    iObject::connect(conn, &iINCConnection::messageReceived, this, &iINCServer::dispatchConnectionMessage, iShell::DirectConnection);
    iObject::connect(conn->m_protocol, &iINCProtocol::binaryDataReceived, conn, &iINCConnection::onBinaryDataReceived, iShell::DirectConnection);

    // AFTER EventSource is attached, configure event monitoring
    // Accepted connections are already established, monitor read events only
    incDevice->configEventAbility(true, false);

    // NOW start EventSource monitoring (attach to EventDispatcher)
    // This ensures no race condition - signals are connected before events can arrive
    iEventDispatcher* dispatcher = iEventDispatcher::instance();
    if (!dispatcher || !incDevice->startEventMonitoring(dispatcher)) {
        ilog_error("[", objectName(), "] Failed to start event monitoring for client device");
        m_supervisor->release(connId);
        conn->deleteLater();  // Will also delete protocol and device
        return;
    }

    // Store connection
    m_connections[connId] = conn;

    IEMIT invokeMethod(this, &iINCServer::clientConnected, conn);
    ilog_debug("[", objectName(), "] New client connected, ID:", connId, " from [", incDevice->peerAddress(), "]");
}

void iINCServer::handleListenersLost(xuint32 session, xint32 errorCode)
{
    if (!m_listening || (session != m_listenSession)) return;

    ilog_error("[", objectName(), "] Closing server: every listener failed, last error ", errorCode);
    iINCServer::close();
}

void iINCServer::expireHandshake(xuint32 connId)
{
    ConnectionMap::iterator it = m_connections.find(connId);
    if ((it == m_connections.end()) || it->second->isClosing())
        return;

    iINCConnection* conn = it->second;
    m_supervisor->record(iINCSupervisor::EVENT_HANDSHAKE_TIMEOUT, conn);
    conn->byebye(INC_ERROR_TIMEOUT);
}

namespace {
struct LivenessFinding
{
    xuint32 connId;
    iINCAdmission::Liveness liveness;
};
}

void iINCServer::checkLiveness()
{
    // Acting on a connection may close it and edit the table, so every connection is rated first
    iVarLengthArray<LivenessFinding, 16> findings;
    for (ConnectionMap::const_iterator it = m_connections.begin(); it != m_connections.end(); ++it) {
        const iINCConnection* conn = it->second;
        if (conn->isClosing())
            continue;

        const iINCProtocol* protocol = conn->m_protocol;
        LivenessFinding finding;
        finding.connId = it->first;
        finding.liveness = m_supervisor->checkLiveness(conn, protocol->metrics().messagesReceived(), protocol->writeBlockedSince());
        if (iINCAdmission::LIVE != finding.liveness)
            findings.append(finding);
    }

    for (int i = 0; i < findings.size(); ++i) {
        ConnectionMap::iterator it = m_connections.find(findings[i].connId);
        if (it == m_connections.end())
            continue;

        iINCConnection* conn = it->second;
        switch (findings[i].liveness) {
        case iINCAdmission::PROBE:
            // Liveness counts whatever traffic the probe brings back, so nothing waits for its PONG
            conn->m_protocol->forwardMessage(iINCMessage(INC_MSG_PING, conn->connectionId(), conn->m_protocol->nextSequence()));
            break;
        case iINCAdmission::DEAD:
            conn->byebye(INC_ERROR_TIMEOUT);
            break;
        default:
            // Nothing reaches a peer that stopped reading, not even a BYEBYE
            conn->close();
            break;
        }
    }
}

iINCConnection* iINCServer::connection(xuint32 connId) const
{
    // The IO thread creates and destroys connections; anywhere else the pointer could dangle.
    if (iThread::currentThread() != (m_ioThread ? m_ioThread : thread())) {
        ilog_warn("[", objectName(), "] connection() called outside the IO thread");
        return IX_NULLPTR;
    }

    ConnectionMap::const_iterator it = m_connections.find(connId);
    return (it != m_connections.end()) ? it->second : IX_NULLPTR;
}

static void disposeDisconnectedConnection(iObject* connection)
{
    iThread* owner = connection->thread();
    iThread* current = iThread::currentThread();
    if (owner && (owner == current || owner->isRunning())) {
        connection->deleteLater();
        return;
    }
    if (owner)
        owner->wait();
    if (connection->moveToThread(current))
        delete connection;
}

void iINCServer::onConnectionClosed(iINCConnection* conn)
{
    IX_UNUSED(conn);
}

void iINCServer::notifyClientDisconnected(iSharedPtr<iObject> connection)
{
    IEMIT clientDisconnected(static_cast<iINCConnection*>(connection.data()));
}

void iINCServer::onClientDisconnected(iINCConnection* conn)
{
    ConnectionMap::iterator it = m_connections.find(conn->connectionId());
    if (it == m_connections.end())
        return;
    m_connections.erase(it);

    // Connections that never finished their handshake are routine under load; keep them out of the info log
    const bool established = m_supervisor && m_supervisor->isEstablished(conn->connectionId());
    if (m_supervisor) m_supervisor->release(conn->connectionId());
    if (established)
        ilog_info("[", conn->peerName(), "] Client disconnected, ID:", conn->connectionId());
    else
        ilog_debug("[", conn->peerAddress(), "] Client disconnected before its handshake, ID:", conn->connectionId());
    onConnectionClosed(conn);
    conn->clearChannels();
    iSharedPtr<iObject> notification(conn, &disposeDisconnectedConnection);
    iObject::invokeMethod(this, &iINCServer::notifyClientDisconnected, notification);
}

void iINCServer::onConnectionBinaryData(iINCConnection* conn, xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data)
{
    handleBinaryData(conn, channelId, seqNum, broadcast, pos, data);
}

void iINCServer::onConnectionErrorOccurred(iINCConnection* conn, xint32 errorCode)
{
    // Clients hang up all the time, and one that was sent away is expected to; only a broken frame tells about the client
    const bool brokenFrame = (INC_ERROR_PROTOCOL_ERROR == errorCode) || (INC_ERROR_MESSAGE_TOO_LARGE == errorCode);
    if (m_supervisor && brokenFrame && !conn->isClosing())
        m_supervisor->record(iINCSupervisor::EVENT_PROTOCOL_VIOLATION, conn,
                             iString((INC_ERROR_PROTOCOL_ERROR == errorCode) ? "malformed frame" : "frame too large"));
    else
        ilog_debug("[", conn->peerName(), "] Device error occurred, connection ID:", conn->connectionId(), " error:", errorCode);
    conn->close();
}

_iINCPStream::_iINCPStream(iINCServer* server, xuint32 channelId, iString name, Mode mode, iObject* parent)
    : iINCChannel(name, parent)
    , m_mode(mode)
    , m_channelId(channelId)
    , m_server(server)
{}

void _iINCPStream::onBinaryDataReceived(iINCConnection* conn, xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data)
{
    m_server->onConnectionBinaryData(conn, channelId, seqNum, broadcast, pos, data);
}

void iINCServer::dispatchConnectionMessage(iINCConnection* conn, const iINCMessage& msg)
{
    // A client that says BYEBYE leaves at once, also in its handshake or while it is being sent away
    if (INC_MSG_BYEBYE == msg.type()) {
        xint32 errorCode = INC_OK;
        msg.payload().getInt32(errorCode);
        if (INC_OK == errorCode)
            ilog_debug("[", conn->peerAddress(), "] Client says BYEBYE, connection ID:", conn->connectionId());
        else
            ilog_info("[", conn->peerAddress(), "] Client says BYEBYE: ", iINCErrorString(errorCode),
                      " (error ", errorCode, "), connection ID:", conn->connectionId());
        conn->close();
        return;
    }

    // A connection that said BYEBYE takes no more requests; it only waits for its client to hang up
    if (conn->isClosing())
        return;

    if (m_supervisor && ((INC_MSG_PING == msg.type()) || (INC_MSG_HANDSHAKE == msg.type()))) {
        // Both are answered without doing any work, which makes them cheap to flood with
        if (!m_supervisor->allowProbe(conn)) {
            conn->byebye(INC_ERROR_PROTOCOL_ERROR);
            return;
        }

        // A datagram source is unverified until its handshake; answering it could reflect traffic at a spoofed address
        if ((INC_MSG_PING == msg.type()) && conn->m_protocol->device()->isDatagram()
            && !m_supervisor->isEstablished(conn->connectionId()))
            return;
    }

    onConnectionMessageReceived(conn, msg);
}

bool iINCServer::admitEstablished(iINCConnection* conn)
{
    if (!m_supervisor || m_supervisor->establish(conn->connectionId(), conn->m_protocol->device()))
        return true;

    conn->byebye(INC_ERROR_TOO_MANY_CONNS);
    return false;
}

void iINCServer::refuseHandshake(iINCConnection* conn, xint32 errorCode, const iString& reason)
{
    if (m_supervisor) m_supervisor->record(iINCSupervisor::EVENT_HANDSHAKE_FAILED, conn, reason);
    conn->byebye(errorCode);
}

void iINCServer::closeOnViolation(iINCConnection* conn, const iString& reason)
{
    if (m_supervisor) m_supervisor->record(iINCSupervisor::EVENT_PROTOCOL_VIOLATION, conn, reason);
    conn->byebye(INC_ERROR_PROTOCOL_ERROR);
}

void iINCServer::onConnectionMessageReceived(iINCConnection* conn, const iINCMessage& msg)
{
    if (msg.type() & 0x1) return;

    if (msg.type() != INC_MSG_HANDSHAKE && msg.type() != INC_MSG_PING
        && !(conn->m_handshake && conn->m_handshake->state() == iINCHandshake::STATE_COMPLETED)) {
        closeOnViolation(conn, iString("request before handshake"));
        return;
    }

    switch (msg.type()) {
        case INC_MSG_HANDSHAKE:
            handleHandshake(conn, msg);
            break;
        case INC_MSG_METHOD_CALL:
            handleMethodCall(conn, msg);
            break;
        case INC_MSG_STREAM_OPEN:
            handleStreamOpen(conn, msg);
            break;
        case INC_MSG_STREAM_CLOSE:
            handleStreamClose(conn, msg);
            break;
        case INC_MSG_SUBSCRIBE:
            handleSubscribeRequest(conn, msg);
            break;
        case INC_MSG_UNSUBSCRIBE:
            handleUnsubscribeRequest(conn, msg);
            break;
        case INC_MSG_PING: {
            iINCMessage pong(INC_MSG_PONG, msg.channelID(), msg.sequenceNumber());
            conn->sendMessage(pong);
            break;
        }
        default:
            if (m_supervisor)
                m_supervisor->record(iINCSupervisor::EVENT_UNHANDLED_MESSAGE, conn,
                                     iString::asprintf("type %d", static_cast<int>(msg.type())));
            break;
    }
}

void iINCServer::handleMethodCall(iINCConnection* conn, const iINCMessage& msg)
{
    xuint16 version;
    iString method;
    iByteArray args;
    if (!msg.payload().getUint16(version)
        || !msg.payload().getString(method)
        || !msg.payload().getBytes(args)
        || !msg.payload().eof()) {
        if (m_supervisor) m_supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("METHOD_CALL"));
        replyMethod(conn, msg.sequenceNumber(), INC_ERROR_INVALID_MESSAGE, iByteArray());
        return;
    }

    if (m_supervisor) {
        const iINCAdmission::Limits& limits = m_supervisor->limits();
        const iINCConnection::CallAdmission admission = conn->admitCall(msg.sequenceNumber(), limits.maxPendingCalls, limits.callTimeout);
        if (iINCConnection::CALL_REPEATED == admission) {
            // Running it again could repeat its side effects
            m_supervisor->record(iINCSupervisor::EVENT_REPEATED_CALL, conn);
            return;
        }

        if (iINCConnection::CALL_REFUSED == admission) {
            m_supervisor->record(iINCSupervisor::EVENT_CALL_QUOTA, conn);
            replyMethod(conn, msg.sequenceNumber(), INC_ERROR_RESOURCE_UNAVAILABLE, iByteArray());
            return;
        }
    }

    handleMethod(conn, msg.sequenceNumber(), method, version, args);
}

void iINCServer::handleStreamOpen(iINCConnection* conn, const iINCMessage& msg)
{
    iString name;
    xuint32 mode = 0;
    bool peerWantsShmNegotiation = false;

    if (!msg.payload().getString(name)
        || !msg.payload().getUint32(mode)
        || !msg.payload().getBool(peerWantsShmNegotiation)) {
        if (m_supervisor) m_supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("STREAM_OPEN"));
        return;
    }

    // A refusal carries only the int32 error code, before any shared memory is set up for the stream
    const int channelLimit = m_supervisor ? m_supervisor->limits().maxChannels : 0;
    if ((channelLimit > 0) && (conn->channelCount() >= channelLimit)) {
        m_supervisor->record(iINCSupervisor::EVENT_CHANNEL_QUOTA, conn);
        iINCMessage refusal(INC_MSG_STREAM_OPEN_ACK, msg.channelID(), msg.sequenceNumber());
        refusal.payload().putInt32(INC_ERROR_RESOURCE_UNAVAILABLE);
        conn->sendMessage(refusal);
        return;
    }

    // If client requested SHM negotiation, decide and reply
    xuint16 negotiontedShmType = 0;
    xuint16 clientSupportedTypes = 0;
    iByteArray clientShmName;
    if (peerWantsShmNegotiation) {
        if (!msg.payload().getUint16(clientSupportedTypes)
            || !msg.payload().getBytes(clientShmName)) {
            if (m_supervisor) m_supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("STREAM_OPEN shared memory info"));
            return;
        }

        // Check if we should enable shared memory:
        // 1. Server config allows shared memory
        // 2. Connection is local (same machine)
        // 3. Client and server have compatible memory types
        // 4. Private memory cannot be exported to the peer.
        negotiontedShmType = clientSupportedTypes & m_config.sharedMemoryType() & (MEMTYPE_SHARED_MEMFD | MEMTYPE_SHARED_POSIX);
        if (m_config.disableSharedMemory() || !conn->isLocal())
            negotiontedShmType = 0;

        // A connection keeps the pool chosen by its first negotiation.
        if (negotiontedShmType && !conn->mempool()) {
            iSharedDataPointer<iMemPool> pool = m_globalPool;
            if (!pool || !(negotiontedShmType & pool->type())) {
                // Peer bytes carry no guaranteed terminator; own a copy before using them as a C string.
                const iByteArray prefix(clientShmName.constData(), clientShmName.size());
                pool = createSharedPool(conn->peerName().toUtf8().constData(), prefix.constData(), negotiontedShmType,
                                        m_config.sharedMemorySize(), true, m_config.sharedMemoryBlockSize());
            }
            conn->enableMempool(pool);
        }

        // Never advertise shared memory the connection cannot serve; without a pool the peer copies.
        if (negotiontedShmType)
            negotiontedShmType = conn->mempool() ? conn->mempool()->type() : 0;

        ilog_debug("[", conn->peerName(), "][", msg.channelID(), "][", msg.sequenceNumber(),
                    "] Negotiont SHM: client support", clientSupportedTypes, ", and server support ", m_config.sharedMemoryType(), ", result ", negotiontedShmType);
    }

    // Allocate channel
    xuint32 channelId = conn->registerChannel(new _iINCPStream(this, ++m_nextChannelId, name, static_cast<iINCChannel::Mode>(mode)));

    // Send reply with allocated channel ID using type-safe API
    iINCMessage reply(INC_MSG_STREAM_OPEN_ACK, msg.channelID(), msg.sequenceNumber());
    reply.payload().putUint32(channelId);
    reply.payload().putBool(peerWantsShmNegotiation);
    if (peerWantsShmNegotiation) {
        reply.payload().putUint16(negotiontedShmType);
        reply.payload().putBytes(conn->mempool() ? iByteArray(conn->mempool()->prefix()) : iByteArray());
        reply.payload().putInt32(conn->mempool() ? conn->mempool()->size() : 0);
        reply.setExtFd(conn->mempool() ? conn->mempool()->fd() : -1);
    }

    ilog_debug("[", conn->peerName(), "][", channelId, "][", msg.sequenceNumber(), "] Allocated stream \"", name, "\", mode=", mode);
    conn->sendMessage(reply);
    IEMIT iObject::invokeMethod(this, &iINCServer::streamOpened, conn, channelId, name, mode);
}

void iINCServer::handleStreamClose(iINCConnection* conn, const iINCMessage& msg)
{
    xuint32 channelId = msg.channelID();
    if (!msg.payload().eof()) {
        if (m_supervisor) m_supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("STREAM_CLOSE"));
        return;
    }

    delete conn->unregisterChannel(channelId);

    ilog_debug("[", conn->peerName(), "][", channelId, "][", msg.sequenceNumber(), "] Channel released and confirmed");
    iINCMessage reply(INC_MSG_STREAM_CLOSE_ACK, msg.channelID(), msg.sequenceNumber());
    conn->sendMessage(reply);
    IEMIT invokeMethod(this, &iINCServer::streamClosed, conn, channelId);
}

void iINCServer::handleSubscribeRequest(iINCConnection* conn, const iINCMessage& msg)
{
    iString pattern;
    if (!msg.payload().getString(pattern) || !msg.payload().eof()) {
        if (m_supervisor) m_supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("SUBSCRIBE"));
        iINCMessage ack(INC_MSG_SUBSCRIBE_ACK, msg.channelID(), msg.sequenceNumber());
        ack.payload().putInt32(INC_ERROR_INVALID_MESSAGE);
        conn->sendMessage(ack);
        return;
    }

    const int subscriptionLimit = m_supervisor ? m_supervisor->limits().maxSubscriptions : 0;
    if ((subscriptionLimit > 0) && (static_cast<int>(conn->m_subscriptions.size()) >= subscriptionLimit)
        && (std::find(conn->m_subscriptions.begin(), conn->m_subscriptions.end(), pattern) == conn->m_subscriptions.end())) {
        m_supervisor->record(iINCSupervisor::EVENT_SUBSCRIPTION_QUOTA, conn);
        iINCMessage ack(INC_MSG_SUBSCRIBE_ACK, msg.channelID(), msg.sequenceNumber());
        ack.payload().putInt32(INC_ERROR_RESOURCE_UNAVAILABLE);
        conn->sendMessage(ack);
        return;
    }

    if (handleSubscribe(conn, pattern)) {
        conn->addSubscription(pattern);
        iINCMessage ack(INC_MSG_SUBSCRIBE_ACK, msg.channelID(), msg.sequenceNumber());
        ack.payload().putInt32(INC_OK);
        conn->sendMessage(ack);
    } else {
        iINCMessage ack(INC_MSG_SUBSCRIBE_ACK, msg.channelID(), msg.sequenceNumber());
        ack.payload().putInt32(INC_ERROR_ACCESS_DENIED);
        conn->sendMessage(ack);
    }
}

void iINCServer::handleUnsubscribeRequest(iINCConnection* conn, const iINCMessage& msg)
{
    iString pattern;
    if (!msg.payload().getString(pattern) || !msg.payload().eof()) {
        if (m_supervisor) m_supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("UNSUBSCRIBE"));
        return;
    }

    conn->removeSubscription(pattern);
    iINCMessage ack(INC_MSG_UNSUBSCRIBE_ACK, msg.channelID(), msg.sequenceNumber());
    ack.payload().putInt32(INC_OK);
    conn->sendMessage(ack);
}

void iINCServer::handleHandshake(iINCConnection* conn, const iINCMessage& msg)
{
    iINCHandshake* handshake = conn->m_handshake;
    if (!handshake) {
        ilog_warn("[", conn->peerName(), "][", msg.channelID(), "][", msg.sequenceNumber(),
                "] Received handshake message but no handshake handler set");
        return;
    }

    if (iINCHandshake::STATE_COMPLETED == handshake->state()) {
        // A datagram client repeats its handshake when the answer was lost; a stream never loses one
        if (!conn->m_protocol->device()->isDatagram()) {
            closeOnViolation(conn, iString("repeated handshake"));
            return;
        }

        iINCMessage ackMsg(INC_MSG_HANDSHAKE_ACK, conn->connectionId(), msg.sequenceNumber());
        ackMsg.payload().setData(handshake->response());
        conn->sendMessage(ackMsg);
        return;
    }

    // Process handshake - uses custom binary protocol, access raw data
    const iByteArray response = handshake->processHandshake(msg.payload().data());
    if (handshake->state() != iINCHandshake::STATE_COMPLETED) {
        const xint32 errorCode = handshake->errorCode();
        const iString reason = handshake->errorMessage();
        conn->clearHandshake();
        refuseHandshake(conn, errorCode, reason);
        return;
    }

    if (!admitEstablished(conn))
        return;

    // Store client info
    const iINCHandshakeData& remote = handshake->remoteData();
    conn->setPeerName(remote.nodeName);
    conn->setPeerProtocolVersion(remote.protocolVersion);

    // Send handshake ACK with raw binary response
    iINCMessage ackMsg(INC_MSG_HANDSHAKE_ACK, conn->connectionId(), msg.sequenceNumber());
    ackMsg.payload().setData(response);  // Handshake uses custom binary protocol
    conn->sendMessage(ackMsg);

    ilog_info("[", conn->peerName(), "][", msg.channelID(), "][", msg.sequenceNumber(),
                "] Handshake completed with ", remote.nodeName);
    IEMIT invokeMethod(this, &iINCServer::clientReady, conn);
}

void iINCServer::sendMethodReply(iINCConnection* conn, xuint32 seqNum, xint32 errorCode, const iByteArray& result)
{
    IX_ASSERT(conn);
    iINCMessage reply(INC_MSG_METHOD_REPLY, conn->connectionId(), seqNum);
    reply.payload().putInt32(errorCode);
    reply.payload().putBytes(result);
    // Calls are counted on the IO thread, so the reply settles its call there; on that thread this is a direct call
    invokeMethod(conn, &iINCConnection::deliverReply, reply);
}

void iINCServer::replyMethod(iINCConnection* conn, xuint32 seqNum, xint32 errorCode, const iByteArray& result)
{
    iINCMessage msg(INC_MSG_METHOD_REPLY, conn->connectionId(), seqNum);
    msg.payload().putInt32(errorCode);
    msg.payload().putBytes(result);
    conn->sendMessage(msg);
}

void iINCServer::sendBinaryReply(iINCConnection* conn, xuint32 channelId, xuint32 seqNum, bool broadcast, xint32 written)
{
    IX_ASSERT(conn);
    if (broadcast) return;

    iINCMessage msg(INC_MSG_BINARY_DATA_ACK, channelId, seqNum);
    msg.payload().putInt32(written);
    conn->sendMessage(msg);
}

iSharedDataPointer<iINCOperation> iINCServer::sendBinaryData(iINCConnection* conn, xuint32 channel, xint64 pos, const iByteArray& data)
{
    IX_ASSERT(conn);
    // The channel table belongs to the IO thread, which checks the channel when the frame is queued
    return conn->sendBinaryData(channel, pos, data);
}

iByteArray iINCServer::acquireBuffer(xsizetype size)
{
    return iINCProtocol::acquireBuffer(m_globalPool.data(), size);
}

iString iINCServer::dumpMetrics(bool perConnection) const
{
    // Connections belong to the IO thread, or the owner thread without one, so collect there while this thread waits.
    if ((iThread::currentThread() != (m_ioThread ? m_ioThread : thread())) && !m_listenDevices.empty()) {
        __Action request;
        request.kind = __Action::METRICS;
        request.perConnection = perConnection;
        invokeMethod(m_listenDevices[0], &iINCDevice::customer, reinterpret_cast<xintptr>(&request), BlockingQueuedConnection);
        return request.metrics;
    }

    return collectMetrics(perConnection);
}

iString iINCServer::collectMetrics(bool perConnection) const
{
    xuint64 msgTx = 0, msgRx = 0, bytesTx = 0, bytesRx = 0;
    xuint64 binTx = 0, binRx = 0, binInvalid = 0, binUnknown = 0, shmHit = 0, shmMiss = 0;
    xuint64 opsNew = 0, opsDone = 0, opsTimeout = 0;
    xuint64 qDrops = 0, qPeak = 0;
    iString detail;

    for (ConnectionMap::const_iterator it = m_connections.begin(); it != m_connections.end(); ++it) {
        const iINCMetrics::Snapshot s = it->second->m_protocol->metrics().snapshot();
        msgTx      += s.messagesSent;
        msgRx      += s.messagesReceived;
        bytesTx    += s.bytesSent;
        bytesRx    += s.bytesReceived;
        binTx      += s.binaryFramesSent;
        binRx      += s.binaryFramesRecv;
        binInvalid += s.binaryFramesInvalid;
        binUnknown += s.binaryFramesUnknownChannel;
        shmHit     += s.shmHits;
        shmMiss    += s.shmMisses;
        opsNew     += s.operationsCreated;
        opsDone    += s.operationsCompleted;
        opsTimeout += s.operationsTimeout;
        qDrops     += s.sendQueueDrops;
        if (s.sendQueuePeak > qPeak) qPeak = s.sendQueuePeak;

        if (perConnection) {
            detail += iString::asprintf(
                "\n  [%s#%u] msg tx/rx=%llu/%llu bytes tx/rx=%llu/%llu "
                "bin tx/rx=%llu/%llu binDropped invalid/unknownChannel=%llu/%llu shm hit/miss=%llu/%llu "
                "ops new/done/timeout=%llu/%llu/%llu "
                "queueDrops=%llu queuePeak=%llu",
                it->second->peerName().toUtf8().constData(),
                (unsigned)it->second->connectionId(),
                (unsigned long long)s.messagesSent, (unsigned long long)s.messagesReceived,
                (unsigned long long)s.bytesSent, (unsigned long long)s.bytesReceived,
                (unsigned long long)s.binaryFramesSent, (unsigned long long)s.binaryFramesRecv,
                (unsigned long long)s.binaryFramesInvalid, (unsigned long long)s.binaryFramesUnknownChannel,
                (unsigned long long)s.shmHits, (unsigned long long)s.shmMisses,
                (unsigned long long)s.operationsCreated, (unsigned long long)s.operationsCompleted,
                (unsigned long long)s.operationsTimeout,
                (unsigned long long)s.sendQueueDrops, (unsigned long long)s.sendQueuePeak);
        }
    }

    iString result = iString::asprintf(
        "INC Metrics: msg tx/rx=%llu/%llu bytes tx/rx=%llu/%llu "
        "bin tx/rx=%llu/%llu binDropped invalid/unknownChannel=%llu/%llu shm hit/miss=%llu/%llu "
        "ops new/done/timeout=%llu/%llu/%llu "
        "queueDrops=%llu queuePeak=%llu "
        "connections=%llu",
        (unsigned long long)msgTx, (unsigned long long)msgRx,
        (unsigned long long)bytesTx, (unsigned long long)bytesRx,
        (unsigned long long)binTx, (unsigned long long)binRx,
        (unsigned long long)binInvalid, (unsigned long long)binUnknown,
        (unsigned long long)shmHit, (unsigned long long)shmMiss,
        (unsigned long long)opsNew, (unsigned long long)opsDone,
        (unsigned long long)opsTimeout,
        (unsigned long long)qDrops, (unsigned long long)qPeak,
        (unsigned long long)m_connections.size());
    if (m_supervisor) result += m_supervisor->metrics();
    result += detail;
    return result;
}

void iINCServer::clientConnected(iINCConnection* conn) ISIGNAL(clientConnected, conn)

void iINCServer::clientReady(iINCConnection* conn) ISIGNAL(clientReady, conn)

void iINCServer::clientDisconnected(iINCConnection* conn) ISIGNAL(clientDisconnected, conn)

void iINCServer::streamOpened(iINCConnection* conn, xuint32 channelId, iString name, xuint32 mode) ISIGNAL(streamOpened, conn, channelId, name, mode)

void iINCServer::streamClosed(iINCConnection* conn, xuint32 channelId) ISIGNAL(streamClosed, conn, channelId)

} // namespace iShell
