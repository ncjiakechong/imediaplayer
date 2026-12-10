/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincrouter.cpp
/// @brief   Transparent connection proxy (Router) implementation
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#include <core/inc/iincrouter.h>
#include <core/inc/iincconnection.h>
#include <core/inc/iincmessage.h>
#include <core/inc/iincerror.h>
#include <core/inc/iincoperation.h>
#include <core/kernel/ieventdispatcher.h>

#include <core/io/ilog.h>

#include "inc/iincengine.h"
#include "inc/iincdevice.h"
#include "inc/iincprotocol.h"
#include "inc/iinchandshake.h"
#include "inc/iincsupervisor.h"
#include "thread/icacheallocator.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

// ---- Pending reliable downstream->upstream forward awaiting upstream ACK ----
// Holds `data` (and thus any SHM-backed block) alive until the upstream
// confirms delivery, then the downstream client is acknowledged. This keeps
// reliability end-to-end and paces the client's inflight window to the real
// forward rate (back-pressure) when bridging local -> external.
struct iINCRouter::PendingForward
{
    iINCRouter*         router;
    iINCRouterBridge*   bridge;
    iINCOperation*      op;
    iByteArray          data;
    xuint32             channel;
    xuint32             seqNum;
};

// ---- Per-client bridge: data + signal receiver (plain struct) ----
// Lives on the IO thread of its client connection, which points to it while the bridge is up.
struct iINCRouterBridge
{
    // In-flight reliable forwards stored by value, so the list nodes recycle
    // through iCacheAllocator's lock-free pool (same pattern as TimerContainer)
    // - no manual free list needed.
    typedef std::list<iINCRouter::PendingForward, iCacheAllocator<iINCRouter::PendingForward> > PendingForwardList;

    iINCRouter*         router;
    iINCConnection*     downstream;
    iINCDevice*         upstreamDevice;
    iINCProtocol*       upstreamProto;
    iByteArray          upPayload;
    iByteArray          downAck;           ///< Answer to the client's handshake, repeated when a datagram client lost it
    xuint32             clientSeqNum;
    bool                handshakeComplete;
    iString             clientTargetServer;
    iString             resolvedUrl;
    bool                shmPassthrough;
    PendingForwardList  pendingForwards;   ///< in-flight reliable forwards

    iINCRouterBridge(iINCRouter* r)
        : router(r)
        , downstream(IX_NULLPTR)
        , upstreamDevice(IX_NULLPTR)
        , upstreamProto(IX_NULLPTR)
        , clientSeqNum(0)
        , handshakeComplete(false)
        , shmPassthrough(false)
    {}

    void onConnected()              { router->handleUpstreamConnected(this); }
    void onMessage(iINCMessage msg) { router->handleUpstreamRawMessage(this, msg); }
    void onDownMessage(iINCMessage msg) { if (msg.type() == INC_MSG_BINARY_DATA_ACK) router->onConnectionMessageReceived(downstream, msg); }
    void onError(xint32 ec)         { router->onUpstreamError(this, ec); }
    void onDisconnected()           { router->onUpstreamDisconnected(this); }
    void onUpBinaryData(xuint32 ch, xuint32 seq, bool broadcast, xint64 pos, iByteArray data)
                                    { router->onUpstreamBinaryData(this, ch, seq, broadcast, pos, data); }
    void onDownBinaryData(xuint32 ch, xuint32 seq, bool broadcast, xint64 pos, iByteArray data)
                                    { router->onDownstreamBinaryData(this, ch, seq, broadcast, pos, data); }
};

void iINCRouter::cancelPendingForwards(iINCRouterBridge* bridge)
{
    // Detach the completion callbacks and drop our operation refs; clear()
    // then destroys each node's iByteArray and recycles it to the pool.
    for (iINCRouterBridge::PendingForwardList::iterator pit = bridge->pendingForwards.begin();
         pit != bridge->pendingForwards.end(); ++pit) {
        pit->op->setFinishedCallback(IX_NULLPTR, IX_NULLPTR);
        pit->op->deref();
    }
    bridge->pendingForwards.clear();
}

iINCRouter::iINCRouter(const iStringView& name, iObject *parent)
    : iINCServer(name, parent)
    , m_maxHopCount(8)
{
}

iINCRouter::~iINCRouter()
{
    // Closing removes every bridge along with the client connection that holds it
    close();
}

void iINCRouter::addRoute(const iStringView& fromPattern, const iStringView& toTarget)
{
    RouteEntry entry;
    entry.fromPattern = iRegularExpression(fromPattern.toString());
    // Such a route can never match; said once here rather than for every client routed past it
    if (!entry.fromPattern.isValid()) {
        ilog_warn("[", objectName(), "] Ignoring route with invalid pattern ", fromPattern, ": ", entry.fromPattern.errorString());
        return;
    }

    entry.toTarget = toTarget.toString();
    m_routes.push_back(entry);
}

void iINCRouter::clearRoutes()
{
    m_routes.clear();
}

iString iINCRouter::resolveRoute(const iINCConnection* conn) const
{
    iString peerAddr = conn->peerAddress(true);
    for (std::list<RouteEntry>::const_iterator it = m_routes.begin(); it != m_routes.end(); ++it) {
        if (it->fromPattern.match(peerAddr).hasMatch())
            return it->toTarget;
    }
    return iString();
}

void iINCRouter::removeBridge(iINCConnection* conn, xint32 errorCode, bool tellUpstream)
{
    iINCRouterBridge* bridge = conn ? conn->m_bridge : IX_NULLPTR;
    if (!bridge) return;

    conn->m_bridge = IX_NULLPTR;

    // Cancel in-flight forwards first so their completion callbacks cannot fire
    // after the bridge (and its downstream connection) are destroyed.
    cancelPendingForwards(bridge);

    if (bridge->upstreamProto)
        iObject::disconnect(bridge->upstreamProto, IX_NULLPTR, bridge, IX_NULLPTR);
    if (bridge->upstreamDevice)
        iObject::disconnect(bridge->upstreamDevice, IX_NULLPTR, bridge, IX_NULLPTR);
    if (bridge->downstream && bridge->downstream->m_protocol)
        iObject::disconnect(bridge->downstream->m_protocol, IX_NULLPTR, bridge, IX_NULLPTR);
    if (bridge->downstream && bridge->downstream->m_protocol)
        iObject::disconnect(bridge->downstream->m_protocol->device(), IX_NULLPTR, bridge, IX_NULLPTR);
    if (bridge->upstreamProto) {
        bridge->upstreamProto->moveToThread(iThread::currentThread());
        // An upstream reached over datagrams would otherwise keep serving the bridge until its timeout
        if (tellUpstream) {
            iINCMessage notice(INC_MSG_BYEBYE_ACK, 0, 0);
            notice.payload().putInt32(errorCode);
            bridge->upstreamProto->sendMessage(notice);
        }
        bridge->upstreamProto->deleteLater();
    }
    delete bridge;
}

void iINCRouter::onConnectionClosed(iINCConnection* conn)
{
    removeBridge(conn, INC_OK);
}

void iINCRouter::handleUpstreamConnected(iINCRouterBridge* bridge)
{
    if (!bridge->upstreamProto) return;

    iINCMessage hsMsg(INC_MSG_HANDSHAKE, 0, bridge->upstreamProto->nextSequence());
    hsMsg.payload().setData(bridge->upPayload);
    bridge->upstreamProto->sendMessage(hsMsg);
}

void iINCRouter::handleUpstreamRawMessage(iINCRouterBridge* bridge, const iINCMessage& msg)
{
    // Phase 3: intercept first HANDSHAKE_ACK from upstream server
    if (!bridge->handshakeComplete && msg.type() == INC_MSG_HANDSHAKE_ACK) {
        handleHandshakeAck(bridge, msg);
        return;
    }

    // The upstream ends the bridge, refusing it or ending it: its error code is the client's answer
    // too, passed on in a BYEBYE that the client answers. The upstream's own BYEBYE is answered here
    // first; nothing of the router's waits for an answer from it
    const bool byebye = (INC_MSG_BYEBYE == msg.type());
    if (byebye || (INC_MSG_BYEBYE_ACK == msg.type())) {
        iINCConnection* downstream = bridge->downstream;
        if ((!byebye && (0 != msg.sequenceNumber())) || !downstream)
            return;

        xint32 errorCode = bridge->handshakeComplete ? INC_ERROR_DISCONNECTED : INC_ERROR_UPSTREAM_UNREACHABLE;
        msg.payload().getInt32(errorCode);
        // The bridge stops listening to the upstream first, so an answer that fails to go out cannot
        // end the bridge a second time, with another reason
        iINCProtocol* upstream = bridge->upstreamProto;
        removeBridge(downstream, errorCode, false);
        if (byebye && (0 != msg.sequenceNumber()))
            upstream->sendMessage(iINCMessage(INC_MSG_BYEBYE_ACK, msg.channelID(), msg.sequenceNumber()));
        if (downstream->m_supervisor) downstream->m_supervisor->stopTiming(downstream);
        downstream->byebye(errorCode);
        return;
    }

    // Drop messages before handshake completes
    if (!bridge->handshakeComplete) return;

    if (msg.type() == INC_MSG_STREAM_OPEN_ACK) {
        handleStreamOpenAck(bridge, msg);
    }

    // Normal forwarding
    onUpstreamMessage(bridge, msg);
}

void iINCRouter::handleHandshakeAck(iINCRouterBridge* bridge, const iINCMessage& msg)
{
    iINCHandshakeData serverData;
    if (!iINCHandshake::deserializeHandshakeData(msg.payload().data(), serverData)) {
        ilog_error("Router: failed to parse upstream handshake ACK");
        iINCConnection* ds = bridge->downstream;
        removeBridge(ds, INC_ERROR_HANDSHAKE_FAILED);
        // The client is not at fault, and the upstream may recover
        if (ds) {
            if (ds->m_supervisor) ds->m_supervisor->stopTiming(ds);
            ds->byebye(INC_ERROR_UPSTREAM_UNREACHABLE);
        }
        return;
    }

    // Validate server identity against client's targetServer (if provided).
    // Covers: absolute URL, plain name, and domain://Name.
    if (!bridge->clientTargetServer.isEmpty()
        && (bridge->clientTargetServer != bridge->resolvedUrl)
        && !bridge->clientTargetServer.endsWith(serverData.nodeName)) {
        // The client names the server it expects, so it can make this fail as often as it connects
        ilog_debug("Router: server identity mismatch, client expected: ",
                    bridge->clientTargetServer, ", got nodeName: ",
                    serverData.nodeName, ", resolvedUrl: ", bridge->resolvedUrl);
        iINCConnection* ds = bridge->downstream;
        removeBridge(ds, INC_ERROR_HANDSHAKE_FAILED);
        if (ds) refuseHandshake(ds, INC_ERROR_SERVER_NOT_FOUND, iString("server identity mismatch"));
        return;
    }

    // Build ACK for downstream client
    iINCHandshakeData ackData;
    ackData.protocolVersion = serverData.protocolVersion;
    ackData.nodeName = serverData.nodeName;
    ackData.nodeId = serverData.nodeId;
    ackData.capabilities = serverData.capabilities | iINCHandshakeData::CAP_ROUTER;
    ackData.hopCount = serverData.hopCount;

    if (bridge->downstream) {
        iINCConnection* downstream = bridge->downstream;
        const xuint32 downstreamId = downstream->connectionId();
        // Limits apply before the client learns that the bridge is up; a refusal tears the bridge down
        if (!admitEstablished(downstream))
            return;

        bridge->downAck = iINCHandshake::serializeHandshakeData(ackData);
        iINCMessage ackMsg(INC_MSG_HANDSHAKE_ACK, downstreamId, bridge->clientSeqNum);
        ackMsg.payload().setData(bridge->downAck);
        downstream->sendMessage(ackMsg);
        // A failed write closes the downstream connection, and its teardown deletes the bridge.
        if (downstream->m_bridge != bridge)
            return;

        // Resume downstream reads
        downstream->m_protocol->device()->configEventAbility(true, false);

        // Clear downstream handshake handler (no longer needed)
        downstream->clearHandshake();
    }

    bridge->handshakeComplete = true;

    // Without an IO thread these signals run their slots right here, which may tear the bridge down
    iINCConnection* downstream = bridge->downstream;
    xuint32 connId = downstream ? downstream->connectionId() : 0;
    ilog_info("Router: bridge established [", connId, "] \xe2\x86\x92 ", serverData.nodeName);

    if (downstream)
        invokeMethod(this, &iINCServer::notifyClientReady, sessionOf(downstream), downstream);
    // Asked again: a clientReady() handler that ran right here may have closed the client, of which nothing more is said
    invokeMethod(this, &iINCRouter::notifyUpstreamConnected, sessionOf(downstream), downstream, serverData.nodeName);
}

// ---- Message interception (override of iINCServer) ----
void iINCRouter::onConnectionMessageReceived(iINCConnection* conn, const iINCMessage& msg)
{
    // Handshake from client → start routing
    if (msg.type() == INC_MSG_HANDSHAKE) {
        handleRouterHandshake(conn, msg);
        return;
    }

    // PING/PONG: handle locally, don't forward
    if (msg.type() == INC_MSG_PING) {
        iINCMessage pong(INC_MSG_PONG, msg.channelID(), msg.sequenceNumber());
        conn->sendMessage(pong);
        return;
    }
    if (msg.type() == INC_MSG_PONG) return;

    // All other messages (including ACKs like BINARY_DATA_ACK): forward to upstream
    iINCRouterBridge* bridge = conn->m_bridge;
    if (!bridge) {
        closeOnViolation(conn, iString("request before handshake"));
        return;
    }

    // Only a datagram request can overtake the bridge's setup, and datagrams may be lost anyway
    if (!bridge->handshakeComplete || !bridge->upstreamProto) {
        ilog_debug("[", objectName(), "][", conn->connectionId(), "] Bridge not ready, dropping message type:", msg.type());
        return;
    }

    if (msg.type() == INC_MSG_STREAM_OPEN) {
        handleStreamOpen(bridge, conn, msg);
        return;
    }

    // The client waits for the reply, which onUpstreamMessage() passes on; holding an operation here
    // for each request would pile up with every one the upstream leaves unanswered
    bridge->upstreamProto->forwardMessage(msg);
}

// ---- Upstream → Downstream forwarding ----

void iINCRouter::onUpstreamMessage(iINCRouterBridge* bridge, const iINCMessage& msg)
{
    // PING from upstream server: respond locally
    if (msg.type() == INC_MSG_PING) {
        iINCMessage pong(INC_MSG_PONG, msg.channelID(), msg.sequenceNumber());
        bridge->upstreamProto->sendMessage(pong);
        return;
    }

    if (!bridge->downstream) return;

    // Every upstream binary ACK answers a router forward; onUpstreamForwardComplete replies to the client.
    if (msg.type() == INC_MSG_BINARY_DATA_ACK) return;

    // Forward to downstream client transparently
    iINCConnection* downstream = bridge->downstream;
    iSharedDataPointer<iINCOperation> operation = downstream->sendMessage(msg);
    if (operation && operation->getState() == iINCOperation::STATE_FAILED
        && (downstream->m_bridge == bridge))
        downstream->close();
}

void iINCRouter::onUpstreamError(iINCRouterBridge* bridge, xint32 errorCode)
{
    iINCConnection* downstream = bridge->downstream;
    if (!downstream) return;

    // The bridge is over; its upstream, which failed, would only report that again
    const bool established = bridge->handshakeComplete;
    removeBridge(downstream, errorCode, false);

    // Before the bridge is up, any client can make this happen once per connection
    if (!established) {
        ilog_debug("[", objectName(), "][", downstream->connectionId(), "] Upstream error:", errorCode);
        refuseHandshake(downstream, INC_ERROR_UPSTREAM_UNREACHABLE, iString("upstream unreachable"));
        return;
    }

    ilog_warn("[", objectName(), "][", downstream->connectionId(), "] Upstream error:", errorCode);
    if (downstream->m_supervisor) downstream->m_supervisor->stopTiming(downstream);
    downstream->byebye(INC_ERROR_DISCONNECTED);
}

void iINCRouter::onUpstreamDisconnected(iINCRouterBridge* bridge)
{
    iINCConnection* downstream = bridge->downstream;
    if (!downstream) return;

    const bool established = bridge->handshakeComplete;
    removeBridge(downstream, INC_ERROR_DISCONNECTED, false);

    if (!established) {
        ilog_debug("[", objectName(), "][", downstream->connectionId(), "] Upstream disconnected");
        refuseHandshake(downstream, INC_ERROR_UPSTREAM_UNREACHABLE, iString("upstream unreachable"));
        return;
    }

    ilog_info("[", objectName(), "][", downstream->connectionId(), "] Upstream disconnected");
    if (downstream->m_supervisor) downstream->m_supervisor->stopTiming(downstream);
    downstream->byebye(INC_ERROR_DISCONNECTED);
}

// ---- Binary data forwarding ----

static xsizetype binaryCopyEnvelope()
{
    iINCTagStruct envelope;
    envelope.putInt64(0);
    envelope.putBytes(iByteArrayView("x", 1));
    return envelope.size() - 1;
}

void iINCRouter::onUpstreamBinaryData(iINCRouterBridge* bridge, xuint32 channel, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data)
{
    if (!bridge->downstream) return;
    iINCConnection* downstream = bridge->downstream;

    // Upstream SHM blocks are foreign to the downstream pool, so they always take the copy path.
    static const xsizetype envelope = binaryCopyEnvelope();
    xint32 written = static_cast<xint32>(data.size());
    if (data.size() + envelope > iINCMessageHeader::MAX_MESSAGE_SIZE) {
        ilog_notice("[", objectName(), "][", bridge->downstream->connectionId(), "] Frame too large to forward: ", data.size());
        written = -1;
    } else {
        downstream->sendBinaryData(channel, pos, data);
        if (downstream->m_bridge != bridge) return;
    }
    if (broadcast) return;

    iINCMessage ack(INC_MSG_BINARY_DATA_ACK, channel, seqNum);
    ack.payload().putInt32(written);
    bridge->upstreamProto->sendMessage(ack);
}

void iINCRouter::onDownstreamBinaryData(iINCRouterBridge* bridge, xuint32 channel, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data)
{
    if (!bridge->handshakeComplete || !bridge->upstreamProto) return;

    // Fire-and-forget from the client stays fire-and-forget end to end.
    if (broadcast) {
        bridge->upstreamProto->sendBinaryData(channel, true, pos, data);
        return;
    }

    // Reliable client stream: forward with delivery tracking and defer the
    // client ACK until the upstream confirms. The deferred ACK back-pressures
    // the client's inflight window to the true end-to-end rate, and keeping
    // `data` referenced until then preserves any SHM-backed block's lifetime.
    iINCConnection* downstream = bridge->downstream;
    // Reuse the client's sequence so forwards share one sequence space with its other requests.
    iINCMessage frame(INC_MSG_BINARY_DATA, channel, seqNum);
    frame.payload().putInt64(pos);
    frame.payload().putBytes(data);
    iSharedDataPointer<iINCOperation> op = bridge->upstreamProto->sendMessage(frame);
    if (downstream->m_bridge != bridge) return;
    if (!op) {
        sendBinaryReply(bridge->downstream, channel, seqNum, false, -1);
        return;
    }

    // Track the forward by value inside the bridge's pooled list; a list
    // node's address is stable for the element's lifetime, so it doubles as
    // the completion-callback token.
    bridge->pendingForwards.push_back(PendingForward());
    PendingForward* pf = &bridge->pendingForwards.back();
    pf->router  = this;
    pf->bridge  = bridge;
    pf->op      = op.data();
    pf->data    = data;
    pf->channel = channel;
    pf->seqNum  = seqNum;

    op->ref();   // hold the operation until the forward completes
    op->setFinishedCallback(&iINCRouter::onUpstreamForwardComplete, pf);
}

void iINCRouter::onUpstreamForwardComplete(iINCOperation* op, void* userData)
{
    PendingForward*   pf     = static_cast<PendingForward*>(userData);
    iINCRouter*       self   = pf->router;
    iINCRouterBridge* bridge = pf->bridge;
    iINCConnection*   downstream = bridge->downstream;
    const xuint32 channel = pf->channel;
    const xuint32 sequence = pf->seqNum;
    xint32 written = -1;
    if (op->getState() == iINCOperation::STATE_DONE) {
        iINCTagStruct result = op->resultData();
        if (!result.getInt32(written) || !result.eof() || written < -1 || written > pf->data.size())
            written = -1;
    }

    for (iINCRouterBridge::PendingForwardList::iterator pit = bridge->pendingForwards.begin();
         pit != bridge->pendingForwards.end(); ++pit) {
        if (&(*pit) == pf) {
            bridge->pendingForwards.erase(pit);
            break;
        }
    }
    op->deref();
    if (downstream)
        self->sendBinaryReply(downstream, channel, sequence, false, written);
}

// ---- SHM passthrough ----
void iINCRouter::handleStreamOpen(iINCRouterBridge* bridge, iINCConnection* conn, const iINCMessage& msg)
{
    // Both legs must be local (Unix socket) for SHM passthrough
    bool downstreamLocal = conn->isLocal();
    bool upstreamLocal = bridge->upstreamDevice && bridge->upstreamDevice->isLocal();
    if (downstreamLocal && upstreamLocal) {
        // Forward STREAM_OPEN as-is, let server negotiate SHM directly
        bridge->upstreamProto->forwardMessage(msg);
        return;
    }

    // Strip only SHM negotiation. Preserve the optional stream name so the
    // upstream server sees the same logical channel identity.
    iString name;
    xuint32 mode = 0;
    bool wantsShm = false;
    xuint16 shmType = 0;
    iByteArray shmName;
    if (!msg.payload().getString(name) || !msg.payload().getUint32(mode) || !msg.payload().getBool(wantsShm)) {
        return;
    }
    if (wantsShm && (!msg.payload().getUint16(shmType) || !msg.payload().getBytes(shmName))) {
        return;
    }

    iINCMessage stripped(INC_MSG_STREAM_OPEN, msg.channelID(), msg.sequenceNumber());
    stripped.payload().putString(name);
    stripped.payload().putUint32(mode);
    stripped.payload().putBool(false);
    bridge->upstreamProto->forwardMessage(stripped);
}

void iINCRouter::handleStreamOpenAck(iINCRouterBridge* bridge, const iINCMessage& msg)
{
    // Parse: channelId, peerWantsShmNegotiation
    xuint32 channelId = 0;
    bool hasShmInfo = false;
    msg.payload().getUint32(channelId);
    msg.payload().getBool(hasShmInfo);
    if (!hasShmInfo) return;

    xuint16 negotiatedShmType = 0;
    msg.payload().getUint16(negotiatedShmType);
    if (0 == negotiatedShmType) return;

    bridge->shmPassthrough = true;
    xuint32 connId = bridge->downstream ? bridge->downstream->connectionId() : 0;
    ilog_debug("[", objectName(), "][", connId, "] SHM passthrough enabled, type=", negotiatedShmType);
}

// ---- Router handshake (Phase 1 → Phase 2 → Phase 3) ----
void iINCRouter::handleRouterHandshake(iINCConnection* conn, const iINCMessage& msg)
{
    iINCRouterBridge* existing = conn->m_bridge;
    if (existing) {
        // A datagram client repeats its handshake when the answer was lost; a stream never loses one
        if (!conn->m_protocol->device()->isDatagram()) {
            closeOnViolation(conn, iString("repeated handshake"));
            return;
        }

        // Still waiting for the upstream: its answer goes to the latest attempt
        if (!existing->handshakeComplete) {
            existing->clientSeqNum = msg.sequenceNumber();
            return;
        }

        iINCMessage ackMsg(INC_MSG_HANDSHAKE_ACK, conn->connectionId(), msg.sequenceNumber());
        ackMsg.payload().setData(existing->downAck);
        conn->sendMessage(ackMsg);
        return;
    }

    // Phase 1: Parse client handshake
    iINCHandshakeData clientData;
    if (!iINCHandshake::deserializeHandshakeData(msg.payload().data(), clientData)) {
        refuseHandshake(conn, INC_ERROR_INVALID_MESSAGE, iString("invalid handshake"));
        return;
    }

    iString targetServer = clientData.targetServer;

    // Validate: hop count
    if (clientData.hopCount >= m_maxHopCount) {
        refuseHandshake(conn, INC_ERROR_HOP_LIMIT_EXCEEDED, iString("hop limit exceeded"));
        return;
    }

    // Resolve route: match scheme-prefixed peerAddress against route table
    iString peerAddr = conn->peerAddress(true);
    iString routeTarget = resolveRoute(conn);
    if (routeTarget.isEmpty()) {
        invokeMethod(this, &iINCRouter::notifyUpstreamFailed, sessionOf(conn), conn, peerAddr, static_cast<xint32>(INC_ERROR_SERVER_NOT_FOUND));
        refuseHandshake(conn, INC_ERROR_SERVER_NOT_FOUND, iString("no route"));
        return;
    }

    // Pause downstream reads during Phase 2 (upstream connection)
    conn->m_protocol->device()->configEventAbility(false, false);

    conn->setPeerName(clientData.nodeName);
    conn->setPeerProtocolVersion(clientData.protocolVersion);

    // Logged once the bridge is up; until then a client can repeat this as often as it connects
    ilog_debug("[", objectName(), "][", conn->connectionId(),
              "] Routing ", clientData.nodeName, " (", peerAddr, ") -> ", routeTarget,
              " (hop=", clientData.hopCount, ")");

    // Phase 2: Create upstream connection to route target (reuse Server's engine)
    iINCDevice* upDevice = engine()->createClientTransport(routeTarget);
    if (!upDevice) {
        // The transport said why; like a failure after connecting, every client routed here meets it
        ilog_debug("[", objectName(), "][", conn->connectionId(),
                   "] Failed to connect upstream: ", routeTarget);
        conn->m_protocol->device()->configEventAbility(true, false);
        invokeMethod(this, &iINCRouter::notifyUpstreamFailed, sessionOf(conn), conn, routeTarget, static_cast<xint32>(INC_ERROR_UPSTREAM_UNREACHABLE));
        refuseHandshake(conn, INC_ERROR_UPSTREAM_UNREACHABLE, iString("upstream unreachable"));
        return;
    }

    // Create protocol for upstream
    // Use IX_NULLPTR as parent: in IO thread mode, 'this' (Router) lives in
    // a different thread from the IO thread where this callback runs.
    // The bridge owns it until removeBridge().
    iINCProtocol* upProto = new iINCProtocol(upDevice, true, IX_NULLPTR);
    upDevice->setParent(upProto);

    // Create bridge (plain struct, serves as signal receiver for DirectConnection)
    xuint32 connId = conn->connectionId();
    iINCRouterBridge* bridge = new iINCRouterBridge(this);
    bridge->downstream = conn;
    bridge->upstreamDevice = upDevice;
    bridge->upstreamProto = upProto;
    bridge->clientSeqNum = msg.sequenceNumber();
    bridge->handshakeComplete = false;
    bridge->clientTargetServer = targetServer;
    bridge->resolvedUrl = routeTarget;
    conn->m_bridge = bridge;

    // Determine SHM capability: strip CAP_STREAM if downstream is not local
    bool downstreamLocal = conn->isLocal();
    iINCHandshakeData upData;
    upData.protocolVersion = clientData.protocolVersion;
    upData.nodeName = clientData.nodeName;
    upData.nodeId = clientData.nodeId;
    upData.authToken = clientData.authToken;
    upData.hopCount = clientData.hopCount + 1;
    upData.targetServer = iString();  // Clear: direct connection to target
    if (downstreamLocal) {
        upData.capabilities = clientData.capabilities;
    } else {
        upData.capabilities = clientData.capabilities & ~iINCHandshakeData::CAP_STREAM;
    }

    bridge->upPayload = iINCHandshake::serializeHandshakeData(upData);

    // Connect upstream transport signals directly to bridge slots.
    // All use DirectConnection: in IO thread mode, these must run in the IO
    // thread where the devices live (same thread as downstream callbacks).
    iObject::connect(upDevice, &iINCDevice::connected, bridge, &iINCRouterBridge::onConnected, iShell::DirectConnection);
    iObject::connect(upDevice, &iINCDevice::errorOccurred, bridge, &iINCRouterBridge::onError, iShell::DirectConnection);
    iObject::connect(upProto, &iINCProtocol::messageReceived, bridge, &iINCRouterBridge::onMessage, iShell::DirectConnection);
    iObject::connect(upProto, &iINCProtocol::binaryDataReceived, bridge, &iINCRouterBridge::onUpBinaryData, iShell::DirectConnection);
    iObject::connect(upProto, &iINCProtocol::errorOccurred, bridge, &iINCRouterBridge::onError, iShell::DirectConnection);
    iObject::connect(upDevice, &iINCDevice::disconnected, bridge, &iINCRouterBridge::onDisconnected, iShell::DirectConnection);

    // Router owns downstream binary delivery after the bridge is established.
    // Remove the connection's normal channel dispatcher to avoid duplicate
    // handling (and duplicate ACKs for legacy non-broadcast messages).
    // Frames forwarded from the upstream belong to channels only the upstream knows
    conn->filterOutgoingFrames(false);
    iObject::disconnect(conn->m_protocol, &iINCProtocol::binaryDataReceived, conn, &iINCConnection::onBinaryDataReceived);
    iObject::connect(conn->m_protocol, &iINCProtocol::binaryDataReceived, bridge, &iINCRouterBridge::onDownBinaryData, iShell::DirectConnection);
    iObject::connect(conn->m_protocol->device(), &iINCDevice::messageReceived, bridge, &iINCRouterBridge::onDownMessage, iShell::DirectConnection);

    // For transports that connect synchronously (e.g. Unix sockets),
    // the connected() signal fires during createClientTransport() — before
    // we connect the bridge slot above. Handle this by checking if the
    // device is already open and sending the upstream handshake directly.
    if (upDevice->isOpen()) {
        handleUpstreamConnected(bridge);
    }

    // The upstream is served on this IO thread, next to the client it bridges, so their signals meet directly
    iEventDispatcher* dispatcher = iEventDispatcher::instance();
    if (!dispatcher || !upDevice->startEventMonitoring(dispatcher)) {
        ilog_error("[", objectName(), "][", connId,
                    "] Failed to start upstream event monitoring");
        conn->m_protocol->device()->configEventAbility(true, false);
        invokeMethod(this, &iINCRouter::notifyUpstreamFailed, sessionOf(conn), conn, targetServer, static_cast<xint32>(INC_ERROR_UPSTREAM_UNREACHABLE));
        removeBridge(conn, INC_ERROR_INTERNAL);
        if (conn->m_supervisor) conn->m_supervisor->stopTiming(conn);
        conn->byebye(INC_ERROR_UPSTREAM_UNREACHABLE);
    }
}

void iINCRouter::notifyUpstreamConnected(xuint32 session, iINCConnection* conn, iString targetServer)
{
    if (isCurrentSession(session))
        IEMIT upstreamConnected(conn, targetServer);
}

void iINCRouter::notifyUpstreamFailed(xuint32 session, iINCConnection* conn, iString targetServer, xint32 errorCode)
{
    if (isCurrentSession(session))
        IEMIT upstreamFailed(conn, targetServer, errorCode);
}

void iINCRouter::upstreamConnected(iINCConnection* conn, iString targetServer) ISIGNAL(upstreamConnected, conn, targetServer)

void iINCRouter::upstreamFailed(iINCConnection* conn, iString targetServer, xint32 errorCode) ISIGNAL(upstreamFailed, conn, targetServer, errorCode)

} // namespace iShell
