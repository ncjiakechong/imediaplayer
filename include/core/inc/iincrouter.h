/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincrouter.h
/// @brief   Transparent connection proxy (Router) for INC framework
/// @details Router accepts client connections and establishes per-client
///          upstream connections to the target server specified in the
///          client's handshake. All messages are transparently forwarded.
///          SHM is passed through (memfd/shmName) when local, or
///          auto-degraded by stripping CAP_STREAM when non-local.
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCROUTER_H
#define IINCROUTER_H

#include <list>

#include <core/inc/iincserver.h>
#include <core/utils/istring.h>
#include <core/utils/iregularexpression.h>

namespace iShell {

class iINCProtocol;
struct iINCRouterBridge;

/// @brief Transparent connection proxy for INC
/// @details Inherits iINCServer to accept downstream clients. For each client,
///          creates a dedicated upstream connection to the target server.
///          Messages are forwarded transparently (no payload parsing, no ID mapping).
///
/// @par Key Properties:
/// - **Per-Client Upstream**: Each client gets its own upstream connection
/// - **SHM Passthrough**: memfd/shmName forwarded directly when local
/// - **Zero ID Mapping**: seqNum and channelId pass through unchanged
/// - **Same Thread**: An upstream connection is served on the IO thread of its client
class IX_CORE_EXPORT iINCRouter : public iINCServer
{
    IX_OBJECT(iINCRouter)
public:
    explicit iINCRouter(const iStringView& name, iObject* parent = IX_NULLPTR);
    ~iINCRouter();

    /// Add a route: clients whose transport address matches fromPattern
    /// will be routed to toTarget. First matching route wins.
    /// @param fromPattern Regex pattern matched against normalised client address;
    ///        a pattern that does not compile is logged and the route is not added
    /// @param toTarget    Absolute server URL (e.g. "tcp://127.0.0.1:5000")
    void addRoute(const iStringView& fromPattern, const iStringView& toTarget);

    /// Remove all routes
    void clearRoutes();

    /// Set maximum hop count to prevent routing loops
    /// @param maxHops Maximum number of router hops (default 8)
    void setMaxHopCount(xuint8 maxHops) { m_maxHopCount = maxHops; }

// signals:
    /// Emitted when upstream connection to target server is established; never for a client already
    /// reported gone. The client connection is valid as in the iINCServer signals (see Threading there).
    void upstreamConnected(iINCConnection* conn, iString targetServer);

    /// Emitted when upstream connection to target server fails
    void upstreamFailed(iINCConnection* conn, iString targetServer, xint32 errorCode);

protected:
    /// Override to intercept messages and forward them
    void onConnectionMessageReceived(iINCConnection* conn, const iINCMessage& msg) IX_OVERRIDE;
    void onConnectionClosed(iINCConnection* conn) IX_OVERRIDE;

    /// Pure virtual stubs — Router forwards all messages, these are never called
    void handleMethod(iINCConnection*, xuint32, const iString&, xuint16, const iByteArray&) IX_OVERRIDE {}
    void handleBinaryData(iINCConnection*, xuint32, xuint32, bool, xint64, const iByteArray&) IX_OVERRIDE {}

private:
    struct PendingForward;

    /// Handle Router-specific handshake (Phase 1 + Phase 2 + Phase 3)
    void handleRouterHandshake(iINCConnection* conn, const iINCMessage& msg);

    /// Handle HANDSHAKE_ACK from upstream: validate, build ACK for downstream
    void handleHandshakeAck(iINCRouterBridge* bridge, const iINCMessage& msg);

    /// Handle STREAM_OPEN: check if both legs are local for SHM passthrough
    void handleStreamOpen(iINCRouterBridge* bridge, iINCConnection* conn, const iINCMessage& msg);

    /// Handle STREAM_OPEN_ACK from upstream: enable SHM passthrough if negotiated
    void handleStreamOpenAck(iINCRouterBridge* bridge, const iINCMessage& msg);

    /// Called when upstream message is received — forward to downstream
    void onUpstreamMessage(iINCRouterBridge* bridge, const iINCMessage& msg);

    /// Called when upstream binary data is received — forward to downstream
    void onUpstreamBinaryData(iINCRouterBridge* bridge, xuint32 channel, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data);

    /// Called when downstream binary data is received — forward to upstream
    void onDownstreamBinaryData(iINCRouterBridge* bridge, xuint32 channel, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data);
    /// Completes a reliable downstream->upstream forward: the downstream client
    /// is acknowledged only after the upstream confirms delivery (end-to-end
    /// reliability + inflight-window back-pressure for local->external bridges).
    static void onUpstreamForwardComplete(iINCOperation* op, void* userData);

    // Cancel and drop all in-flight reliable forwards for a bridge.
    void cancelPendingForwards(iINCRouterBridge* bridge);

    /// Called when upstream connection has an error
    void onUpstreamError(iINCRouterBridge* bridge, xint32 errorCode);

    /// Called when upstream device disconnects
    void onUpstreamDisconnected(iINCRouterBridge* bridge);

    /// Resolve the route for a client connection.
    /// Matches conn->peerAddress(true) (scheme-prefixed) against route table.
    /// @return Target URL on match, empty string if no route matches
    iString resolveRoute(const iINCConnection* conn) const;

    /// Clean up and remove the bridge of a client connection; with @a tellUpstream the upstream is
    /// told with @a errorCode that the bridge ends, which an upstream that ended it itself is not
    void removeBridge(iINCConnection* conn, xint32 errorCode, bool tellUpstream = true);

    /// Handle upstream connected: send handshake
    void handleUpstreamConnected(iINCRouterBridge* bridge);

    /// Handle upstream raw message: handshake ACK or forwarding
    void handleUpstreamRawMessage(iINCRouterBridge* bridge, const iINCMessage& msg);

    /// Emit their signal on the owner thread unless the session that queued them has closed since
    void notifyUpstreamConnected(xuint32 session, iINCConnection* conn, iString targetServer);
    void notifyUpstreamFailed(xuint32 session, iINCConnection* conn, iString targetServer, xint32 errorCode);

    /// Route table entry: fromPattern matches client transport address,
    /// toTarget is the absolute URL of the upstream server.
    struct RouteEntry {
        iRegularExpression fromPattern;  ///< Compiled by addRoute(), matches the client transport address
        iString toTarget;      ///< Absolute URL of the target server
    };

    // Route table: first match wins
    std::list<RouteEntry> m_routes;

    // Maximum hop count
    xuint8 m_maxHopCount;

    friend struct iINCRouterBridge;
    IX_DISABLE_COPY(iINCRouter)
};

} // namespace iShell

#endif // IINCROUTER_H
