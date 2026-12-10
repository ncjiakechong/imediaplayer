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
#include <core/utils/ialgorithms.h>
#include <core/utils/ivarlengtharray.h>
#include <core/io/ilog.h>
#include <core/io/iurl.h>

#include "inc/iincengine.h"
#include "inc/iincprotocol.h"
#include "inc/iincmetrics.h"
#include "inc/iinchandshake.h"
#include "inc/iincadmission.h"
#include "inc/iincsupervisor.h"
#include "inc/iincthreadpool.h"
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

/// The number of the next listening session; 0 stands for none
static xuint32 nextSession(xuint32 session)
{
    return (session + 1) ? (session + 1) : 1;
}

iINCServer::iINCServer(const iStringView& name, iObject *parent)
    : iObject(iString(name), parent)
    , m_state(STATE_NOT_LISTENING)
    , m_listenSession(1)
    , m_liveListeners(0)
    , m_engine(new iINCEngine(this))
    , m_pool(IX_NULLPTR)
    , m_idCounter(0)
{
    // The public header cannot see the private one that lists the events
    IX_COMPILER_VERIFY(EVENT_KINDS == iINCSupervisor::EVENT_COUNT);

    if (!m_engine->initialize()) {
        ilog_error("[", objectName(), "] Failed to initialize engine");
    }
}

iINCServer::~iINCServer()
{
    close();

    m_engine->shutdown();
    delete m_engine;
}

void iINCServer::setConfig(const iINCServerConfig& config)
{
    if (STATE_NOT_LISTENING != m_state) {
        ilog_warn("[", objectName(), "] Configuration ignored while listening; set it before listenOn() or after close()");
        return;
    }

    m_config = config;
}

int iINCServer::listenOn(const iStringView& url)
{
    if (STATE_LISTENING == m_state) {
        ilog_warn("[", objectName(), "] Already listening");
        return INC_ERROR_INVALID_STATE;
    }

    if (STATE_CLOSING == m_state) {
        // The close() still running would tear down what the server holds, the next session included
        ilog_warn("[", objectName(), "] Still closing; listen again once close() returned");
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

    // Create listening devices for each URL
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
        ilog_info("[", objectName(), "] Listening on ", singleUrl);
    }

    if(m_listenDevices.empty()) {
        ilog_error("[", objectName(), "] No valid listen URLs provided");
        close();
        return INC_ERROR_INVALID_ARGS;
    }

    // The pool runs the IO threads, a supervisor on each serving the connections there; close() belongs
    // to the owner thread. The threads accepting connections are the pool's primaries, one per
    // listener while there are enough of them; they share a ledger and count per source on their own.
    const bool threaded = m_config.enableIOThread();
    const int size = threaded ? std::max(m_config.ioThreadPoolSize(), 1) : 1;
    const int primaries = std::max(std::min(size, static_cast<int>(m_listenDevices.size())), 1);
    m_pool = new iINCThreadPool(objectName(), "iINCServer.IOThread-" + objectName(), size, threaded, m_config.highPriority(),
                                m_config.ioThreadIdleTimeoutMs(), &iINCSupervisor::createMember, &iINCSupervisor::memberIdle);
    m_liveListeners = static_cast<int>(m_listenDevices.size());
    for (int i = 0; i < EVENT_KINDS; ++i)
        m_events[i] = 0;

    iINCAdmission::Ledger* ledger = new iINCAdmission::Ledger(iINCAdmission::limitsOf(m_config), primaries);
    ledger->setGateHandler(&iINCSupervisor::onPendingGate, m_pool);
    iVarLengthArray<iObject*, 8> supervisors;
    for (int i = 0; i < primaries; ++i)
        supervisors.append(new iINCSupervisor(this, m_listenSession, m_pool, i, ledger));

    // Listeners outnumbering the threads share them round robin; a datagram listener's peers share its
    // socket, so they stay on its thread
    const int clusterThreads = std::max(m_config.clusterThreads(), 1);
    for (size_t i = 0; i < m_listenDevices.size(); ++i) {
        iINCDevice* listener = m_listenDevices[i];
        static_cast<iINCSupervisor*>(supervisors[static_cast<int>(i) % primaries])->addListener(
            listener, listener->isDatagram() ? 1 : clusterThreads, m_config.clusterSpawnThreshold());
    }

    if (!m_pool->start(supervisors.constData(), primaries)) {
        ilog_error("[", objectName(), "] No IO thread for the listeners");
        close();
        return INC_ERROR_RESOURCE_UNAVAILABLE;
    }

    // Each supervisor starts its listeners on its own thread, so no connection arrives before it is in place
    for (size_t i = 0; threaded && (i < m_listenDevices.size()); ++i)
        m_listenDevices[i]->moveToThread(m_pool->thread(static_cast<int>(i) % primaries));
    for (int i = 0; i < primaries; ++i)
        invokeMethod(static_cast<iINCSupervisor*>(supervisors[i]), &iINCSupervisor::startListening);

    m_state = STATE_LISTENING;
    return INC_OK;
}

void iINCServer::close()
{
    // A handler called below may call it again; the outer call finishes the job
    if (STATE_CLOSING == m_state)
        return;

    if ((STATE_NOT_LISTENING == m_state) && !m_pool && !m_globalPool)
        return;

    // What the session still has on its way to this thread is stale from here on, also where a
    // handler called below runs an event loop
    m_state = STATE_CLOSING;
    m_listenSession = nextSession(m_listenSession);
    iINCThreadPool* pool = m_pool;
    iThread* current = iThread::currentThread();
    if (pool) {
        ilog_debug("[", objectName(), "] Stopping IO threads...");
        // Handlers on the IO threads still find the pool until their threads have ended
        pool->stop();
        m_pool = IX_NULLPTR;

        // Every IO thread has ended, so what they served belongs to this thread now. No supervisor
        // accepts, takes over a connection or counts anything from here on, even where a handler
        // called below runs an event loop that delivers what was still posted to them.
        for (int i = 0; i < pool->size(); ++i) {
            if (iINCSupervisor* supervisor = static_cast<iINCSupervisor*>(pool->worker(i)))
                supervisor->shutdown();
        }

        for (int i = 0; i < pool->size(); ++i) {
            iINCSupervisor* supervisor = static_cast<iINCSupervisor*>(pool->worker(i));
            if (!supervisor)
                continue;

            while (iINCConnection* conn = supervisor->takeConnection()) {
                conn->m_supervisor = IX_NULLPTR;
                onConnectionClosed(conn);
                iObject::disconnect(conn, IX_NULLPTR, this, IX_NULLPTR);
                conn->moveToThread(current);
                // Nothing is left to wait for an answer here; the kernel still delivers the notice after the close
                conn->byebye(INC_ERROR_DISCONNECTED, false);
                conn->clearChannels();
                conn->deleteLater();
            }
        }
    }

    // Close listening devices
    for (size_t i = 0; i < m_listenDevices.size(); ++i) {
        m_listenDevices[i]->moveToThread(current);
        m_listenDevices[i]->close();
        m_listenDevices[i]->deleteLater();
    }
    m_listenDevices.clear();

    if (pool) {
        // Without IO threads close() may be reached from inside a supervisor, which still finds the pool on its way out
        if (pool->usesThreads())
            delete pool;
        else
            pool->deleteLater();
    }

    m_globalPool.reset();
    m_state = STATE_NOT_LISTENING;
    ilog_info("[", objectName(), "] Server closed");
}

iThread* iINCServer::ioThread() const
{
    return (m_pool && m_pool->usesThreads()) ? m_pool->thread(0) : IX_NULLPTR;
}

void iINCServer::broadcastEvent(const iStringView& eventName, xuint16 version, const iByteArray& data)
{
    iINCThreadPool* pool = m_pool;
    if (!pool)
        return;

    // Each IO thread sends it to the subscribers among its own connections
    const iString name = eventName.toString();
    for (int i = 0; i < pool->size(); ++i) {
        if (iINCSupervisor* supervisor = static_cast<iINCSupervisor*>(pool->acquire(i))) {
            invokeMethod(supervisor, &iINCSupervisor::deliverEvent, name, version, data);
            pool->release(i);
        }
    }
}

bool iINCServer::handleSubscribe(iINCConnection* conn, const iString& pattern)
{
    // Default: allow all subscriptions
    IX_UNUSED(conn);
    IX_UNUSED(pattern);
    return true;
}

xuint32 iINCServer::nextId()
{
    // 0 stands for none, and registerChannel() refuses it, so skip it on wrap-around
    const xuint32 id = ++m_idCounter;
    return id ? id : ++m_idCounter;
}

void iINCServer::attachConnection(iINCSupervisor* supervisor, iINCDevice* incDevice, xuint32 connId)
{
    // Create connection object (it will create protocol internally)
    iINCConnection* conn = new iINCConnection(incDevice, connId);
    conn->m_supervisor = supervisor;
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
        supervisor->forget(connId);
        conn->m_supervisor = IX_NULLPTR;
        conn->deleteLater();  // Will also delete protocol and device
        return;
    }

    supervisor->insert(conn);
    invokeMethod(this, &iINCServer::notifyClientConnected, supervisor->session(), conn);
    ilog_debug("[", objectName(), "] New client connected, ID:", connId, " from [", incDevice->peerAddress(), "]");
}

void iINCServer::onListenerRetired(xuint32 session, xint32 errorCode)
{
    if (!isCurrentSession(session)) return;

    if (--m_liveListeners > 0) {
        ilog_warn("[", objectName(), "] ", m_liveListeners, " listener(s) left");
        return;
    }

    ilog_error("[", objectName(), "] Closing server: every listener failed, last error ", errorCode);
    iINCServer::close();
}

iINCConnection* iINCServer::connection(xuint32 connId) const
{
    // An IO thread creates and destroys its connections; anywhere else the pointer could dangle.
    iINCSupervisor* supervisor = m_pool ? static_cast<iINCSupervisor*>(m_pool->currentWorker()) : IX_NULLPTR;
    if (!supervisor) {
        if (m_pool)
            ilog_warn("[", objectName(), "] connection() called outside the IO threads");
        return IX_NULLPTR;
    }

    return supervisor->connection(connId);
}

/// Deletes a connection on its own thread once the owner thread is done with its disconnection
/// @details Runs where the last reference to the notice goes, usually on the owner thread. A thread found
///          running has not been asked to end yet, so it deletes the connection, if need be on its way out.
///          Only the owner thread asks IO threads to end: close() waits for them, and the timer that retires
///          an idle one runs after this notice, which was posted before the thread went idle.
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

xuint32 iINCServer::sessionOf(const iINCConnection* conn)
{
    return (conn && conn->m_supervisor) ? conn->m_supervisor->session() : 0;
}

void iINCServer::notifyClientConnected(xuint32 session, iINCConnection* conn)
{
    if (isCurrentSession(session))
        IEMIT clientConnected(conn);
}

void iINCServer::notifyClientReady(xuint32 session, iINCConnection* conn)
{
    if (isCurrentSession(session))
        IEMIT clientReady(conn);
}

void iINCServer::notifyClientDisconnected(xuint32 session, iSharedPtr<iObject> connection)
{
    if (isCurrentSession(session))
        IEMIT clientDisconnected(static_cast<iINCConnection*>(connection.data()));
}

void iINCServer::notifyStreamOpened(xuint32 session, iINCConnection* conn, xuint32 channelId, iString name, xuint32 mode)
{
    if (isCurrentSession(session))
        IEMIT streamOpened(conn, channelId, name, mode);
}

void iINCServer::notifyStreamClosed(xuint32 session, iINCConnection* conn, xuint32 channelId)
{
    if (isCurrentSession(session))
        IEMIT streamClosed(conn, channelId);
}

void iINCServer::onClientDisconnected(iINCConnection* conn)
{
    iINCSupervisor* supervisor = conn->m_supervisor;
    bool established = false;
    if (!supervisor || !supervisor->release(conn, &established))
        return;
    conn->m_supervisor = IX_NULLPTR;

    // Connections that never finished their handshake are routine under load; keep them out of the info log
    if (established)
        ilog_info("[", conn->peerName(), "] Client disconnected, ID:", conn->connectionId());
    else
        ilog_debug("[", conn->peerAddress(), "] Client disconnected before its handshake, ID:", conn->connectionId());
    onConnectionClosed(conn);
    conn->clearChannels();
    iSharedPtr<iObject> notification(conn, &disposeDisconnectedConnection);
    iObject::invokeMethod(this, &iINCServer::notifyClientDisconnected, supervisor->session(), notification);
    // Last: a thread that serves no connection any more may go back to the pool, or end
    supervisor->unload();
}

void iINCServer::onConnectionBinaryData(iINCConnection* conn, xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data)
{
    handleBinaryData(conn, channelId, seqNum, broadcast, pos, data);
}

void iINCServer::onConnectionErrorOccurred(iINCConnection* conn, xint32 errorCode)
{
    // Clients hang up all the time, and one that was sent away is expected to; only a broken frame tells about the client
    const bool brokenFrame = (INC_ERROR_PROTOCOL_ERROR == errorCode) || (INC_ERROR_MESSAGE_TOO_LARGE == errorCode);
    if (conn->m_supervisor && brokenFrame)
        conn->m_supervisor->record(iINCSupervisor::EVENT_PROTOCOL_VIOLATION, conn,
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
    // A client leaves at once, also in its handshake or while it is being sent away: a BYEBYE gets its
    // answer first, and a BYEBYE_ACK of sequence 0 ends the connection unanswered
    const bool byebye = (INC_MSG_BYEBYE == msg.type());
    if (byebye || ((INC_MSG_BYEBYE_ACK == msg.type()) && (0 == msg.sequenceNumber()))) {
        xint32 errorCode = INC_OK;
        msg.payload().getInt32(errorCode);
        if (INC_OK == errorCode)
            ilog_debug("[", conn->peerAddress(), "] Client says BYEBYE, connection ID:", conn->connectionId());
        else
            ilog_info("[", conn->peerAddress(), "] Client says BYEBYE: ", iINCErrorString(errorCode),
                      " (error ", errorCode, "), connection ID:", conn->connectionId());
        if (byebye && (0 != msg.sequenceNumber()))
            conn->sendMessage(iINCMessage(INC_MSG_BYEBYE_ACK, msg.channelID(), msg.sequenceNumber()));
        conn->close();
        return;
    }

    // Any other answers the server's own BYEBYE, whose operation closes the connection
    if (INC_MSG_BYEBYE_ACK == msg.type())
        return;

    iINCSupervisor* supervisor = conn->m_supervisor;
    if (supervisor && ((INC_MSG_PING == msg.type()) || (INC_MSG_HANDSHAKE == msg.type()))) {
        // Both are answered without doing any work, which makes them cheap to flood with
        if (!supervisor->allowProbe(conn)) {
            conn->byebye(INC_ERROR_PROTOCOL_ERROR, false);
            return;
        }

        // A datagram source is unverified until its handshake; answering it could reflect traffic at a spoofed address
        if ((INC_MSG_PING == msg.type()) && conn->m_protocol->device()->isDatagram()
            && !supervisor->isEstablished(conn->connectionId()))
            return;
    }

    onConnectionMessageReceived(conn, msg);
}

bool iINCServer::admitEstablished(iINCConnection* conn)
{
    if (!conn->m_supervisor || conn->m_supervisor->establish(conn))
        return true;

    conn->m_supervisor->stopTiming(conn);
    conn->byebye(INC_ERROR_TOO_MANY_CONNS);
    return false;
}

void iINCServer::refuseHandshake(iINCConnection* conn, xint32 errorCode, const iString& reason)
{
    if (conn->m_supervisor) {
        conn->m_supervisor->record(iINCSupervisor::EVENT_HANDSHAKE_FAILED, conn, reason);
        conn->m_supervisor->stopTiming(conn);
    }
    conn->byebye(errorCode);
}

void iINCServer::closeOnViolation(iINCConnection* conn, const iString& reason)
{
    if (conn->m_supervisor) conn->m_supervisor->record(iINCSupervisor::EVENT_PROTOCOL_VIOLATION, conn, reason);
    conn->byebye(INC_ERROR_PROTOCOL_ERROR, false);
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
            if (conn->m_supervisor)
                conn->m_supervisor->record(iINCSupervisor::EVENT_UNHANDLED_MESSAGE, conn,
                                           iString::asprintf("type %d", static_cast<int>(msg.type())));
            break;
    }
}

void iINCServer::handleMethodCall(iINCConnection* conn, const iINCMessage& msg)
{
    iINCSupervisor* supervisor = conn->m_supervisor;
    xuint16 version;
    iString method;
    iByteArray args;
    if (!msg.payload().getUint16(version)
        || !msg.payload().getString(method)
        || !msg.payload().getBytes(args)
        || !msg.payload().eof()) {
        if (supervisor) supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("METHOD_CALL"));
        replyMethod(conn, msg.sequenceNumber(), INC_ERROR_INVALID_MESSAGE, iByteArray());
        return;
    }

    if (supervisor) {
        const iINCAdmission::Limits& limits = supervisor->limits();
        const iINCConnection::CallAdmission admission = conn->admitCall(msg.sequenceNumber(), limits.maxPendingCalls, limits.callTimeout);
        if (iINCConnection::CALL_REPEATED == admission) {
            // Running it again could repeat its side effects
            supervisor->record(iINCSupervisor::EVENT_REPEATED_CALL, conn);
            return;
        }

        if (iINCConnection::CALL_REFUSED == admission) {
            supervisor->record(iINCSupervisor::EVENT_CALL_QUOTA, conn);
            replyMethod(conn, msg.sequenceNumber(), INC_ERROR_RESOURCE_UNAVAILABLE, iByteArray());
            return;
        }
    }

    handleMethod(conn, msg.sequenceNumber(), method, version, args);
}

void iINCServer::handleStreamOpen(iINCConnection* conn, const iINCMessage& msg)
{
    iINCSupervisor* supervisor = conn->m_supervisor;
    iString name;
    xuint32 mode = 0;
    bool peerWantsShmNegotiation = false;

    if (!msg.payload().getString(name)
        || !msg.payload().getUint32(mode)
        || !msg.payload().getBool(peerWantsShmNegotiation)) {
        if (supervisor) supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("STREAM_OPEN"));
        return;
    }

    // A refusal carries only the int32 error code, before any shared memory is set up for the stream
    const int channelLimit = supervisor ? supervisor->limits().maxChannels : 0;
    if ((channelLimit > 0) && (conn->channelCount() >= channelLimit)) {
        supervisor->record(iINCSupervisor::EVENT_CHANNEL_QUOTA, conn);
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
            if (supervisor) supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("STREAM_OPEN shared memory info"));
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
    xuint32 channelId = conn->registerChannel(new _iINCPStream(this, nextId(), name, static_cast<iINCChannel::Mode>(mode)));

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
    invokeMethod(this, &iINCServer::notifyStreamOpened, sessionOf(conn), conn, channelId, name, mode);
}

void iINCServer::handleStreamClose(iINCConnection* conn, const iINCMessage& msg)
{
    xuint32 channelId = msg.channelID();
    if (!msg.payload().eof()) {
        if (conn->m_supervisor) conn->m_supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("STREAM_CLOSE"));
        return;
    }

    iINCChannel* channel = conn->unregisterChannel(channelId);
    const bool released = (IX_NULLPTR != channel);
    delete channel;

    ilog_debug("[", conn->peerName(), "][", channelId, "][", msg.sequenceNumber(), "] Channel released and confirmed");
    iINCMessage reply(INC_MSG_STREAM_CLOSE_ACK, msg.channelID(), msg.sequenceNumber());
    conn->sendMessage(reply);
    if (released) invokeMethod(this, &iINCServer::notifyStreamClosed, sessionOf(conn), conn, channelId);
}

void iINCServer::handleSubscribeRequest(iINCConnection* conn, const iINCMessage& msg)
{
    iINCSupervisor* supervisor = conn->m_supervisor;
    iString pattern;
    if (!msg.payload().getString(pattern) || !msg.payload().eof()) {
        if (supervisor) supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("SUBSCRIBE"));
        iINCMessage ack(INC_MSG_SUBSCRIBE_ACK, msg.channelID(), msg.sequenceNumber());
        ack.payload().putInt32(INC_ERROR_INVALID_MESSAGE);
        conn->sendMessage(ack);
        return;
    }

    const int subscriptionLimit = supervisor ? supervisor->limits().maxSubscriptions : 0;
    if ((subscriptionLimit > 0) && (static_cast<int>(conn->m_subscriptions.size()) >= subscriptionLimit)
        && (std::find(conn->m_subscriptions.begin(), conn->m_subscriptions.end(), pattern) == conn->m_subscriptions.end())) {
        supervisor->record(iINCSupervisor::EVENT_SUBSCRIPTION_QUOTA, conn);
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
        if (conn->m_supervisor) conn->m_supervisor->record(iINCSupervisor::EVENT_MALFORMED_REQUEST, conn, iString("UNSUBSCRIBE"));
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
    invokeMethod(this, &iINCServer::notifyClientReady, sessionOf(conn), conn);
}

void iINCServer::sendMethodReply(iINCConnection* conn, xuint32 seqNum, xint32 errorCode, const iByteArray& result)
{
    IX_ASSERT(conn);
    iINCMessage reply(INC_MSG_METHOD_REPLY, conn->connectionId(), seqNum);
    reply.payload().putInt32(errorCode);
    reply.payload().putBytes(result);
    // Calls are counted on the connection's IO thread, so the reply settles its call there; on that thread this is a direct call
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
    // The channel table belongs to the connection's IO thread, which checks the channel when the frame is queued
    return conn->sendBinaryData(channel, pos, data);
}

iByteArray iINCServer::acquireBuffer(xsizetype size)
{
    return iINCProtocol::acquireBuffer(m_globalPool.data(), size);
}

/// One line of admission counters for dumpMetrics()
static iString admissionMetrics(const iINCAdmission::Ledger& ledger, const iAtomicCounter<xuint64>* events,
                                const std::vector<iINCDevice*>& listeners)
{
    xuint64 droppedDatagrams = 0;
    for (size_t i = 0; i < listeners.size(); ++i)
        droppedDatagrams += listeners[i]->rejectedDatagrams();

    return iString::asprintf(
        "\n  admission: pending stream/datagram=%d/%d (peak %d/%d) established stream/datagram=%d/%d (peak %d/%d) "
        "accepted=%llu refused pending full/per-client=%llu/%llu established full/per-client=%llu/%llu "
        "handshakeFailures=%llu handshakeTimeouts=%llu protocolViolations=%llu "
        "malformedRequests=%llu unhandledMessages=%llu keepalive probes/timeouts=%llu/%llu "
        "writeStalls=%llu pingFloods=%llu quota channels/subscriptions/calls=%llu/%llu/%llu repeatedCalls=%llu "
        "acceptPauses pending/resource=%llu/%llu datagramsDropped=%llu",
        ledger.pendingCount(iINCAdmission::STREAM), ledger.pendingCount(iINCAdmission::DATAGRAM),
        ledger.pendingPeak(iINCAdmission::STREAM), ledger.pendingPeak(iINCAdmission::DATAGRAM),
        ledger.establishedCount(iINCAdmission::STREAM), ledger.establishedCount(iINCAdmission::DATAGRAM),
        ledger.establishedPeak(iINCAdmission::STREAM), ledger.establishedPeak(iINCAdmission::DATAGRAM),
        (unsigned long long)events[iINCSupervisor::EVENT_ACCEPTED].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_REJECTED_PENDING_FULL].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_REJECTED_PENDING_PER_CLIENT].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_REJECTED_ESTABLISHED_FULL].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_REJECTED_ESTABLISHED_PER_CLIENT].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_HANDSHAKE_FAILED].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_HANDSHAKE_TIMEOUT].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_PROTOCOL_VIOLATION].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_MALFORMED_REQUEST].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_UNHANDLED_MESSAGE].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_KEEPALIVE_PROBE].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_KEEPALIVE_TIMEOUT].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_WRITE_STALL].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_PROBE_FLOOD].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_CHANNEL_QUOTA].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_SUBSCRIPTION_QUOTA].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_CALL_QUOTA].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_REPEATED_CALL].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_ACCEPT_PAUSED_PENDING].value(),
        (unsigned long long)events[iINCSupervisor::EVENT_ACCEPT_PAUSED_RESOURCE].value(),
        (unsigned long long)droppedDatagrams);
}

iString iINCServer::dumpMetrics(bool perConnection) const
{
    iINCMetricsTally tally;
    int activeThreads = 0;
    int idleThreads = 0;
    iINCThreadPool* pool = m_pool;
    if (pool) {
        // An IO thread takes the counters the others last published, since waiting for one of them
        // could deadlock with it, and lists only its own connections
        const iObject* own = pool->currentWorker();
        for (int i = 0; i < pool->size(); ++i) {
            iINCSupervisor* supervisor = static_cast<iINCSupervisor*>(pool->acquire(i));
            if (!supervisor)
                continue;

            if (supervisor == own)
                supervisor->collectMetrics(perConnection, &tally);
            else if (own)
                supervisor->addPublished(&tally);
            else
                invokeMethod(supervisor, &iINCSupervisor::collectMetrics, perConnection, &tally, iShell::BlockingQueuedConnection);
            pool->release(i);
        }
        pool->threadCounts(&activeThreads, &idleThreads);
    }

    const iINCMetrics::Snapshot& s = tally.totals;
    iString result = iString::asprintf(
        "INC Metrics: msg tx/rx=%llu/%llu bytes tx/rx=%llu/%llu "
        "bin tx/rx=%llu/%llu binDropped invalid/unknownChannel=%llu/%llu shm hit/miss=%llu/%llu "
        "ops new/done/timeout=%llu/%llu/%llu "
        "queueDrops=%llu queuePeak=%llu "
        "connections=%llu ioThreads active/idle=%d/%d",
        (unsigned long long)s.messagesSent, (unsigned long long)s.messagesReceived,
        (unsigned long long)s.bytesSent, (unsigned long long)s.bytesReceived,
        (unsigned long long)s.binaryFramesSent, (unsigned long long)s.binaryFramesRecv,
        (unsigned long long)s.binaryFramesInvalid, (unsigned long long)s.binaryFramesUnknownChannel,
        (unsigned long long)s.shmHits, (unsigned long long)s.shmMisses,
        (unsigned long long)s.operationsCreated, (unsigned long long)s.operationsCompleted,
        (unsigned long long)s.operationsTimeout,
        (unsigned long long)s.sendQueueDrops, (unsigned long long)s.sendQueuePeak,
        (unsigned long long)tally.connections, activeThreads, idleThreads);
    // The first primary serves for as long as the session, so its ledger is there to read
    if (pool) result += admissionMetrics(*static_cast<iINCSupervisor*>(pool->worker(0))->ledger(), m_events, m_listenDevices);
    result += tally.detail;
    return result;
}

void iINCServer::clientConnected(iINCConnection* conn) ISIGNAL(clientConnected, conn)

void iINCServer::clientReady(iINCConnection* conn) ISIGNAL(clientReady, conn)

void iINCServer::clientDisconnected(iINCConnection* conn) ISIGNAL(clientDisconnected, conn)

void iINCServer::streamOpened(iINCConnection* conn, xuint32 channelId, iString name, xuint32 mode) ISIGNAL(streamOpened, conn, channelId, name, mode)

void iINCServer::streamClosed(iINCConnection* conn, xuint32 channelId) ISIGNAL(streamClosed, conn, channelId)

} // namespace iShell
